#include "proxy/server.hpp"

#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>

#include <algorithm>
#include <array>
#include <string>

#include "proxy/session.hpp"
#include "proxy/tunnel.hpp"
#include "util/logger.hpp"

namespace proxy {

    namespace asio = boost::asio;
    using tcp = asio::ip::tcp;

    namespace {

        constexpr std::chrono::milliseconds kMinAcceptBackoff{10};
        constexpr std::chrono::milliseconds kMaxAcceptBackoff{1000};
        // How many rejected clients may be waiting for their 503 at once; beyond
        // that, extra connections are simply closed so rejection stays cheap.
        constexpr std::int64_t kMaxPendingRejections = 64;
        constexpr std::chrono::seconds kRejectionLinger{1};

        std::string rejection_response(const std::string& status_line, const std::string& extra_headers,
                                       const std::string& body) {
            return "HTTP/1.1 " + status_line + "\r\n" +
                   "Content-Type: text/plain; charset=utf-8\r\n"
                   "Cache-Control: no-store\r\n" +
                   extra_headers + "Connection: close\r\nContent-Length: " + std::to_string(body.size()) +
                   "\r\n\r\n" + body;
        }

        const std::string kServiceUnavailable =
            rejection_response("503 Service Unavailable", "Retry-After: 1\r\n",
                               "503 Service Unavailable: too many client connections\n");
        const std::string kTooManyFromClient =
            rejection_response("503 Service Unavailable", "Retry-After: 1\r\n",
                               "503 Service Unavailable: too many connections from this client\n");
        const std::string kClientForbidden = rejection_response(
            "403 Forbidden", "", "403 Forbidden: this client is not allowed to use the proxy\n");

        bool try_acquire_connection_slot(const std::shared_ptr<ProxyContext>& ctx) {
            auto active = ctx->stats.active_connections.load();
            const auto limit = static_cast<std::int64_t>(ctx->config.max_connections);
            while (active < limit) {
                if (ctx->stats.active_connections.compare_exchange_weak(active, active + 1)) return true;
            }
            return false;
        }

        // Answers a refused connection (503 over a limit, 403 for a client that is
        // not allowed) and closes it.
        //
        // The client usually has already sent its request. Closing a socket with
        // unread input makes the kernel send RST, which can destroy the 503 before
        // the client reads it, so after writing we half-close and drain input for
        // a short while (until the client closes or the linger timer fires).
        class Rejection : public std::enable_shared_from_this<Rejection> {
        public:
            // `response` must outlive the Rejection (it is one of the constants above).
            Rejection(tcp::socket socket, std::shared_ptr<ProxyContext> ctx, const std::string& response)
                : socket_(std::move(socket)),
                  timer_(socket_.get_executor()),
                  ctx_(std::move(ctx)),
                  response_(response) {}
            ~Rejection() { ctx_->stats.pending_rejections--; }

            void start() {
                auto self = shared_from_this();
                timer_.expires_after(kRejectionLinger);
                timer_.async_wait([self](const boost::system::error_code& ec) {
                    if (!ec) self->close();
                });
                asio::async_write(socket_, asio::buffer(response_),
                                  [self](const boost::system::error_code& ec, std::size_t) {
                                      if (ec) return self->close();
                                      boost::system::error_code ignored;
                                      self->socket_.shutdown(tcp::socket::shutdown_send, ignored);
                                      self->drain();
                                  });
            }

        private:
            void drain() {
                socket_.async_read_some(
                    asio::buffer(buffer_),
                    [self = shared_from_this()](const boost::system::error_code& ec, std::size_t) {
                        if (ec) return self->close();
                        self->drain();
                    });
            }

            void close() {
                timer_.cancel();
                boost::system::error_code ignored;
                socket_.close(ignored);
            }

            tcp::socket socket_;
            asio::steady_timer timer_;
            std::shared_ptr<ProxyContext> ctx_;
            const std::string& response_;
            std::array<char, 4096> buffer_{};
        };

    }  // namespace

    bool ProxyContext::try_acquire_client(const std::string& client) {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        auto& count = client_connections_[client];
        if (count >= config.clients.max_per_client) {
            if (count == 0) client_connections_.erase(client);
            return false;
        }
        ++count;
        return true;
    }

    void ProxyContext::release_client(const std::string& client) {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        auto it = client_connections_.find(client);
        if (it == client_connections_.end()) return;
        if (--it->second == 0) client_connections_.erase(it);
    }

    std::size_t ProxyContext::tracked_clients() const {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        return client_connections_.size();
    }

    ConnectionSlot::~ConnectionSlot() {
        if (!client_.empty()) ctx_->release_client(client_);
        ctx_->stats.active_connections--;
    }

    Server::Server(asio::io_context& io, std::shared_ptr<ProxyContext> ctx)
        : io_(io), acceptor_(io), ctx_(std::move(ctx)), accept_retry_timer_(io) {}

    void Server::start() {
        auto address = asio::ip::make_address(ctx_->config.listen_address);
        tcp::endpoint endpoint(address, ctx_->config.port);

        acceptor_.open(endpoint.protocol());
        acceptor_.set_option(tcp::acceptor::reuse_address(true));
        acceptor_.bind(endpoint);
        acceptor_.listen(asio::socket_base::max_listen_connections);
        do_accept();
    }

    void Server::stop() {
        std::vector<std::weak_ptr<Session>> sessions;
        std::vector<std::weak_ptr<Tunnel>> tunnels;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
            stopping_ = true;
            boost::system::error_code ignored;
            acceptor_.close(ignored);
            accept_retry_timer_.cancel();
            sessions.swap(sessions_);
            tunnels.swap(tunnels_);
        }

        for (auto& weak : sessions) {
            if (auto session = weak.lock()) session->shutdown();
        }
        for (auto& weak : tunnels) {
            if (auto tunnel = weak.lock()) tunnel->shutdown();
        }
    }

    void Server::do_accept() {
        // Protect accept initiation against a concurrent stop() closing the acceptor.
        std::lock_guard<std::mutex> accept_lock(mutex_);
        if (stopping_) return;

        // Each connection gets its own strand: all handlers of one session run
        // sequentially, while different sessions run in parallel on the pool.
        acceptor_.async_accept(asio::make_strand(io_),
                               [this](const boost::system::error_code& ec, tcp::socket socket) {
                                   on_accept(ec, std::move(socket));
                               });
    }

    void Server::on_accept(const boost::system::error_code& ec, tcp::socket socket) {
        if (ec == asio::error::operation_aborted) return;  // acceptor closed
        if (ec) {
            // Typically EMFILE/ENFILE/ENOBUFS: retrying at once would fail again
            // immediately and spin. Back off exponentially instead.
            LOG_WARN("accept failed: " << ec.message());
            return retry_accept_later();
        }
        accept_backoff_ = std::chrono::milliseconds{0};

        admit(std::move(socket));
        do_accept();
    }

    void Server::admit(tcp::socket socket) {
        boost::system::error_code ec;
        auto remote = socket.remote_endpoint(ec);
        if (ec) {  // the client is already gone
            socket.close(ec);
            return;
        }
        const auto client = normalize_address(remote.address());
        const auto& policy = ctx_->config.clients;

        if (!policy.client_allowed(client)) {
            ctx_->stats.denied_clients++;
            return reject(std::move(socket), kClientForbidden, "client not in --allow-clients");
        }
        if (!try_acquire_connection_slot(ctx_)) {
            ctx_->stats.rejected_connections++;
            return reject(std::move(socket), kServiceUnavailable, "maximum client connections reached");
        }
        std::string client_key;
        if (policy.max_per_client > 0) {
            client_key = client.to_string();
            if (!ctx_->try_acquire_client(client_key)) {
                ctx_->stats.active_connections--;
                ctx_->stats.rejected_per_client++;
                return reject(std::move(socket), kTooManyFromClient,
                              "maximum connections for this client reached");
            }
        }
        start_session(std::move(socket), std::make_shared<ConnectionSlot>(ctx_, std::move(client_key)));
    }

    void Server::start_session(tcp::socket socket, std::shared_ptr<ConnectionSlot> slot) {
        auto session = std::make_shared<Session>(std::move(socket), ctx_, std::move(slot));
        session->set_tunnel_handler([this](std::shared_ptr<Tunnel> tunnel) {
            bool reject_tunnel = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                reject_tunnel = stopping_;
                if (!reject_tunnel) {
                    tunnels_.erase(std::remove_if(tunnels_.begin(), tunnels_.end(),
                                                  [](const auto& item) { return item.expired(); }),
                                   tunnels_.end());
                    tunnels_.push_back(tunnel);
                }
            }
            if (reject_tunnel) tunnel->shutdown();
        });
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopping_) {
                sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                               [](const auto& item) { return item.expired(); }),
                                sessions_.end());
                sessions_.push_back(session);
                accepted = true;
            }
        }
        if (accepted) session->start();
        else session->shutdown();
    }

    void Server::retry_accept_later() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        accept_backoff_ = std::clamp(accept_backoff_ * 2, kMinAcceptBackoff, kMaxAcceptBackoff);
        accept_retry_timer_.expires_after(accept_backoff_);
        accept_retry_timer_.async_wait([this](const boost::system::error_code& ec) {
            if (!ec) do_accept();
        });
    }

    void Server::reject(tcp::socket socket, const std::string& response, const char* reason) {
        boost::system::error_code ec;
        auto remote = socket.remote_endpoint(ec);
        auto peer = ec ? std::string("?") : remote.address().to_string();
        if (ctx_->stats.pending_rejections.fetch_add(1) >= kMaxPendingRejections) {
            ctx_->stats.pending_rejections--;
            LOG_WARN(reason << " (" << peer << "); closing connection");
            socket.close(ec);
            return;
        }
        LOG_WARN(reason << " (" << peer << "); answering " << response.substr(9, 3));
        std::make_shared<Rejection>(std::move(socket), ctx_, response)->start();
    }

}  // namespace proxy