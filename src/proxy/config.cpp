#include "proxy/config.hpp"

#include <sstream>
#include <string_view>

#include "util/strings.hpp"

namespace proxy {

    namespace {

        bool parse_number(std::string_view s, std::uint64_t min, std::uint64_t max, std::uint64_t& out) {
            return util::parse_uint(s, out) && out >= min && out <= max;
        }

    }  // namespace

    std::string usage(const char* program) {
        std::ostringstream os;
        os << "Usage: " << program << " [options]\n"
            << "\n"
            << "HTTP/1.1 caching proxy (GET/POST/... forwarding, CONNECT tunnelling).\n"
            << "\n"
            << "Options:\n"
            << "  -l, --listen ADDR        address to bind (default 127.0.0.1)\n"
            << "  -p, --port N             port to listen on (default 8080)\n"
            << "  -t, --threads N          worker threads (default: number of CPUs)\n"
            << "      --cache-size MB      total cache size in MiB (default 64)\n"
            << "      --max-object MB      largest cacheable response in MiB (default 8)\n"
            << "      --max-connections N  maximum simultaneous clients (default 16)\n"
            << "      --max-connections-per-client N\n"
            << "                           maximum simultaneous connections from one client\n"
            << "                           address, 0 = no limit (default 0)\n"
            << "      --allow-clients LIST comma separated client addresses or networks that may\n"
            << "                           use the proxy, e.g. 10.0.0.0/8,::1 (default: any client)\n"
            << "      --max-body MB        maximum request/response body in MiB (default 8)\n"
            << "      --no-cache           disable the cache (pure forwarding proxy)\n"
            << "      --max-stale-on-error SEC\n"
            << "                           how stale a cached response may be when served because\n"
            << "                           the origin failed, 0 disables (default 86400)\n"
            << "      --timeout SEC        upstream total and inactivity timeout (default 30)\n"
            << "      --header-timeout SEC time allowed to receive a request's headers (default 15)\n"
            << "      --idle-timeout SEC   idle keep-alive client timeout (default 60)\n"
            << "      --tunnel-timeout SEC idle CONNECT tunnel timeout (default 300)\n"
            << "      --pool-size N        idle keep-alive connections kept to origins,\n"
            << "                           0 disables reuse (default 32)\n"
            << "      --pool-idle-timeout SEC\n"
            << "                           how long an idle origin connection is kept (default 15)\n"
            << "      --connect-ports LIST comma separated ports allowed for CONNECT,\n"
            << "                           or 'any' (default 443)\n"
            << "      --allow-hosts LIST   comma separated destination hosts that may be contacted;\n"
            << "                           '*.example.com' matches subdomains (default: any host)\n"
            << "      --block-private      refuse destinations that resolve to loopback, private,\n"
            << "                           link-local or other non-public addresses\n"
            << "      --auth-file PATH     require Proxy-Authorization: Basic with one of the\n"
            << "                           user:password lines of this file\n"
            << "      --stats MODE         /__proxy/stats access: on | off | auth (default: auth\n"
            << "                           with --auth-file, otherwise on)\n"
            << "      --log-level LEVEL    debug | info | warn | error (default info)\n"
            << "  -h, --help               show this help\n";
        return os.str();
    }

    ParseOutcome parse_command_line(int argc, char** argv) {
        Config cfg;
        ParseOutcome outcome;
        bool stats_set = false;
        const char* program = argc > 0 ? argv[0] : "http_proxy";

        auto error = [&](const std::string& msg) {
            outcome.exit_code = 2;
            outcome.message = msg + "\n\n" + usage(program);
            return outcome;
        };

        for (int i = 1; i < argc; ++i) {
            std::string_view arg = argv[i];
            std::string_view value;

            // Accept both "--opt value" and "--opt=value".
            auto eq = arg.find('=');
            bool inline_value = arg.substr(0, 2) == "--" && eq != std::string_view::npos;
            if (inline_value) {
                value = arg.substr(eq + 1);
                arg = arg.substr(0, eq);
            }
            auto next = [&]() -> bool {
                if (inline_value) return true;
                if (i + 1 >= argc) return false;
                value = argv[++i];
                return true;
            };

            std::uint64_t n = 0;
            if (arg == "-h" || arg == "--help") {
                outcome.message = usage(program);
                return outcome;
            } else if (arg == "-l" || arg == "--listen") {
                if (!next() || value.empty()) return error("missing value for --listen");
                cfg.listen_address = std::string(value);
            } else if (arg == "-p" || arg == "--port") {
                if (!next() || !parse_number(value, 1, 65535, n)) return error("invalid --port");
                cfg.port = static_cast<std::uint16_t>(n);
            } else if (arg == "-t" || arg == "--threads") {
                if (!next() || !parse_number(value, 1, 1024, n)) return error("invalid --threads");
                cfg.threads = static_cast<unsigned>(n);
            } else if (arg == "--max-connections") {
                if (!next() || !parse_number(value, 1, 1024, n)) return error("invalid --max-connections");
                cfg.max_connections = static_cast<std::size_t>(n);
            } else if (arg == "--max-connections-per-client") {
                if (!next() || !parse_number(value, 0, 1024, n))
                    return error("invalid --max-connections-per-client");
                cfg.clients.max_per_client = static_cast<std::size_t>(n);
            } else if (arg == "--allow-clients") {
                if (!next()) return error("missing value for --allow-clients");
                cfg.clients.allowed_clients.clear();
                for (auto item : util::split_list(value)) {
                    IpNetwork network;
                    if (!parse_network(item, network))
                        return error("invalid --allow-clients entry: " + std::string(item));
                    cfg.clients.allowed_clients.push_back(network);
                }
                if (cfg.clients.allowed_clients.empty()) return error("invalid --allow-clients");
            } else if (arg == "--max-body") {
                if (!next() || !parse_number(value, 1, 128, n)) return error("invalid --max-body");
                cfg.limits.max_body_bytes = static_cast<std::size_t>(n) * 1024 * 1024;
            } else if (arg == "--cache-size") {
                if (!next() || !parse_number(value, 1, 1024 * 1024, n)) return error("invalid --cache-size");
                cfg.cache.max_bytes = static_cast<std::size_t>(n) * 1024 * 1024;
            } else if (arg == "--max-object") {
                if (!next() || !parse_number(value, 1, 1024 * 1024, n)) return error("invalid --max-object");
                cfg.cache.max_entry_bytes = static_cast<std::size_t>(n) * 1024 * 1024;
            } else if (arg == "--no-cache") {
                cfg.cache_enabled = false;
            } else if (arg == "--max-stale-on-error") {
                if (!next() || !parse_number(value, 0, 365 * 86400, n))
                    return error("invalid --max-stale-on-error");
                cfg.cache.max_stale_on_error = std::chrono::seconds(n);
            } else if (arg == "--timeout") {
                if (!next() || !parse_number(value, 1, 3600, n)) return error("invalid --timeout");
                cfg.upstream_timeout = std::chrono::seconds(n);
            } else if (arg == "--idle-timeout") {
                if (!next() || !parse_number(value, 1, 3600, n)) return error("invalid --idle-timeout");
                cfg.client_idle_timeout = std::chrono::seconds(n);
            } else if (arg == "--header-timeout") {
                if (!next() || !parse_number(value, 1, 3600, n)) return error("invalid --header-timeout");
                cfg.header_timeout = std::chrono::seconds(n);
            } else if (arg == "--tunnel-timeout") {
                if (!next() || !parse_number(value, 1, 86400, n)) return error("invalid --tunnel-timeout");
                cfg.tunnel_idle_timeout = std::chrono::seconds(n);
            } else if (arg == "--connect-ports") {
                if (!next()) return error("missing value for --connect-ports");
                cfg.connect_ports.clear();
                if (value != "any") {
                    for (auto item : util::split_list(value)) {
                        if (!parse_number(item, 1, 65535, n)) return error("invalid --connect-ports");
                        cfg.connect_ports.push_back(static_cast<std::uint16_t>(n));
                    }
                    if (cfg.connect_ports.empty()) return error("invalid --connect-ports");
                }
            } else if (arg == "--pool-size") {
                if (!next() || !parse_number(value, 0, 1024, n)) return error("invalid --pool-size");
                cfg.pool_size = static_cast<std::size_t>(n);
            } else if (arg == "--pool-idle-timeout") {
                if (!next() || !parse_number(value, 1, 3600, n)) return error("invalid --pool-idle-timeout");
                cfg.pool_idle_timeout = std::chrono::seconds(n);
            } else if (arg == "--allow-hosts") {
                if (!next()) return error("missing value for --allow-hosts");
                cfg.access.allowed_hosts.clear();
                for (auto item : util::split_list(value)) {
                    std::string pattern;
                    if (!parse_host_pattern(item, pattern))
                        return error("invalid --allow-hosts entry: " + std::string(item));
                    cfg.access.allowed_hosts.push_back(std::move(pattern));
                }
                if (cfg.access.allowed_hosts.empty()) return error("invalid --allow-hosts");
            } else if (arg == "--block-private") {
                cfg.access.block_private = true;
            } else if (arg == "--auth-file") {
                if (!next() || value.empty()) return error("missing value for --auth-file");
                std::string message;
                if (!load_credentials(std::string(value), cfg.credentials, message))
                    return error("invalid --auth-file: " + message);
            } else if (arg == "--stats") {
                if (!next()) return error("missing value for --stats");
                if (value == "on") cfg.stats_access = StatsAccess::Public;
                else if (value == "off") cfg.stats_access = StatsAccess::Off;
                else if (value == "auth") cfg.stats_access = StatsAccess::Authenticated;
                else return error("invalid --stats (expected on, off or auth)");
                stats_set = true;
            } else if (arg == "--log-level") {
                if (!next()) return error("missing value for --log-level");
                auto level = log::parse_level(value);
                if (!level) return error("invalid --log-level");
                cfg.log_level = *level;
            } else {
                return error("unknown option: " + std::string(arg));
            }
        }

        // With credentials, the statistics are protected unless asked otherwise.
        if (!stats_set && cfg.credentials.enabled()) cfg.stats_access = StatsAccess::Authenticated;
        if (cfg.stats_access == StatsAccess::Authenticated && !cfg.credentials.enabled()) {
            return error("--stats auth requires --auth-file");
        }

        // Cache entries cannot exceed either the cache capacity or parser body limit.
        if (cfg.cache.max_entry_bytes > cfg.cache.max_bytes) cfg.cache.max_entry_bytes = cfg.cache.max_bytes;
        if (cfg.cache.max_entry_bytes > cfg.limits.max_body_bytes) {
            cfg.cache.max_entry_bytes = cfg.limits.max_body_bytes;
        }

        // Bound aggregate message-body storage across all admitted client sessions.
        constexpr std::size_t kMaxInFlightBodyBytes = 128 * 1024 * 1024;
        if (cfg.max_connections > kMaxInFlightBodyBytes / cfg.limits.max_body_bytes) {
            return error("--max-connections multiplied by --max-body cannot exceed 128 MiB");
        }

        outcome.config = cfg;
        return outcome;
    }

}  // namespace proxy