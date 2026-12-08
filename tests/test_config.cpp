#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "proxy/config.hpp"

namespace {
    proxy::ParseOutcome parse(std::vector<std::string> args) {
        std::vector<char*> argv;
        argv.reserve(args.size());
        for (auto& arg : args) argv.push_back(arg.data());
        return proxy::parse_command_line(static_cast<int>(argv.size()), argv.data());
    }
}

TEST_CASE("command line defaults are applied", "[config]") {
    auto result = parse({"http_proxy"});
    REQUIRE(result.config);
    CHECK(result.exit_code == 0);
    CHECK(result.config->listen_address == "127.0.0.1");
    CHECK(result.config->port == 8080);
    CHECK(result.config->threads == 0);
    CHECK(result.config->max_connections == 16);
    CHECK(result.config->limits.max_body_bytes == 8u * 1024u * 1024u);
    CHECK(result.config->cache_enabled);
    CHECK((result.config->connect_ports == std::vector<std::uint16_t>{443}));
    CHECK(result.config->upstream_timeout == std::chrono::seconds{30});
}

TEST_CASE("command line accepts separated and inline values", "[config]") {
    auto result = parse({
        "http_proxy", "--listen", "0.0.0.0", "--port=9000", "--threads", "4",
        "--cache-size=32", "--max-object", "16", "--max-connections=4", "--max-body", "16",
        "--timeout=45", "--idle-timeout", "90",
        "--tunnel-timeout=600", "--connect-ports", "443,8443", "--log-level", "debug",
    });
    REQUIRE(result.config);
    CHECK(result.config->listen_address == "0.0.0.0");
    CHECK(result.config->port == 9000);
    CHECK(result.config->threads == 4);
    CHECK(result.config->max_connections == 4);
    CHECK(result.config->limits.max_body_bytes == 16u * 1024u * 1024u);
    CHECK(result.config->cache.max_bytes == 32u * 1024u * 1024u);
    CHECK(result.config->cache.max_entry_bytes == 16u * 1024u * 1024u);
    CHECK(result.config->upstream_timeout == std::chrono::seconds{45});
    CHECK(result.config->client_idle_timeout == std::chrono::seconds{90});
    CHECK(result.config->tunnel_idle_timeout == std::chrono::seconds{600});
    CHECK((result.config->connect_ports == std::vector<std::uint16_t>{443, 8443}));
    CHECK(result.config->log_level == proxy::log::Level::Debug);
}

TEST_CASE("numeric options enforce their documented ranges", "[config]") {
    const std::vector<std::vector<std::string>> invalid = {
        {"http_proxy", "--port", "0"}, {"http_proxy", "--port", "65536"},
        {"http_proxy", "--port", "abc"}, {"http_proxy", "--threads", "0"},
        {"http_proxy", "--threads", "1025"}, {"http_proxy", "--max-connections", "--max-connections-per-client", "--allow-clients", "0"},
        {"http_proxy", "--max-connections", "1025"}, {"http_proxy", "--max-body", "0"},
        {"http_proxy", "--max-body", "129"}, {"http_proxy", "--cache-size", "0"},
        {"http_proxy", "--cache-size", "1048577"}, {"http_proxy", "--max-object", "0"},
        {"http_proxy", "--timeout", "3601"}, {"http_proxy", "--idle-timeout", "-1"},
        {"http_proxy", "--tunnel-timeout", "86401"}, {"http_proxy", "--connect-ports", ""},
        {"http_proxy", "--connect-ports", "443,0"}, {"http_proxy", "--connect-ports", "443,65536"},
    };
    for (const auto& args : invalid) {
        CAPTURE(args);
        auto result = parse(args);
        CHECK_FALSE(result.config);
        CHECK(result.exit_code == 2);
        CHECK_FALSE(result.message.empty());
    }
}

TEST_CASE("aggregate in-flight body budget is enforced", "[config]") {
    auto default_budget = parse({"http_proxy", "--max-connections", "16", "--max-body", "8"});
    REQUIRE(default_budget.config);
    auto higher_concurrency = parse({"http_proxy", "--max-connections", "32", "--max-body", "4"});
    REQUIRE(higher_concurrency.config);
    auto invalid = parse({"http_proxy", "--max-connections", "17", "--max-body", "8"});
    CHECK_FALSE(invalid.config);
    CHECK(invalid.exit_code == 2);
}

TEST_CASE("cache object size is clamped to cache capacity and body limit", "[config]") {
    auto result = parse({"http_proxy", "--cache-size", "4", "--max-object", "8", "--max-body", "2"});
    REQUIRE(result.config);
    CHECK(result.config->cache.max_bytes == 4u * 1024u * 1024u);
    CHECK(result.config->cache.max_entry_bytes == 2u * 1024u * 1024u);
    CHECK(result.config->limits.max_body_bytes == result.config->cache.max_entry_bytes);
}

TEST_CASE("CONNECT port policy accepts any or a validated list", "[config]") {
    auto any = parse({"http_proxy", "--connect-ports", "any"});
    REQUIRE(any.config);
    CHECK(any.config->connect_ports.empty());
    auto list = parse({"http_proxy", "--connect-ports=443,8443,443"});
    REQUIRE(list.config);
    CHECK((list.config->connect_ports == std::vector<std::uint16_t>{443, 8443, 443}));
}

TEST_CASE("missing values and unknown options are rejected", "[config]") {
    const std::vector<std::vector<std::string>> invalid = {
        {"http_proxy", "--listen"}, {"http_proxy", "--port"}, {"http_proxy", "--threads"},
        {"http_proxy", "--cache-size"}, {"http_proxy", "--max-object"}, {"http_proxy", "--timeout"},
        {"http_proxy", "--idle-timeout"}, {"http_proxy", "--tunnel-timeout"},
        {"http_proxy", "--connect-ports"}, {"http_proxy", "--log-level"}, {"http_proxy", "--unknown"},
    };
    for (const auto& args : invalid) {
        CAPTURE(args);
        auto result = parse(args);
        CHECK_FALSE(result.config);
        CHECK(result.exit_code == 2);
    }
}

TEST_CASE("help exits successfully without producing a config", "[config]") {
    auto result = parse({"http_proxy", "--help"});
    CHECK_FALSE(result.config);
    CHECK(result.exit_code == 0);
    CHECK(result.message.find("Usage: http_proxy") != std::string::npos);
}

TEST_CASE("access policy options are parsed", "[config]") {
    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK(defaults.config->access.allowed_hosts.empty());
    CHECK_FALSE(defaults.config->access.block_private);

    auto result = parse({"http_proxy", "--allow-hosts", "Example.com, *.cdn.test", "--block-private"});
    REQUIRE(result.config);
    CHECK((result.config->access.allowed_hosts == std::vector<std::string>{"example.com", "*.cdn.test"}));
    CHECK(result.config->access.block_private);

    auto inline_value = parse({"http_proxy", "--allow-hosts=api.test"});
    REQUIRE(inline_value.config);
    CHECK((inline_value.config->access.allowed_hosts == std::vector<std::string>{"api.test"}));
}

TEST_CASE("invalid access policy options are rejected", "[config]") {
    for (auto value : {"", ",", "bad host", "*", "ex*ample.com"}) {
        INFO(value);
        auto result = parse({"http_proxy", "--allow-hosts", value});
        CHECK_FALSE(result.config);
        CHECK(result.exit_code == 2);
    }
    CHECK_FALSE(parse({"http_proxy", "--allow-hosts"}).config);
}

TEST_CASE("upstream pool options are parsed", "[config]") {
    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK(defaults.config->pool_size == 32);
    CHECK(defaults.config->pool_idle_timeout == std::chrono::seconds{15});

    auto result = parse({"http_proxy", "--pool-size", "0", "--pool-idle-timeout=5"});
    REQUIRE(result.config);
    CHECK(result.config->pool_size == 0);
    CHECK(result.config->pool_idle_timeout == std::chrono::seconds{5});

    CHECK_FALSE(parse({"http_proxy", "--pool-size", "1025"}).config);
    CHECK_FALSE(parse({"http_proxy", "--pool-idle-timeout", "0"}).config);
}

TEST_CASE("help lists every option the parser accepts", "[config]") {
    auto help = parse({"http_proxy", "--help"}).message;
    for (auto option : {"--listen",         "--port",         "--threads",
                        "--cache-size",     "--max-object",   "--max-connections",
                        "--max-body",       "--no-cache",     "--max-stale-on-error",
                        "--timeout",        "--idle-timeout", "--header-timeout",
                        "--tunnel-timeout", "--pool-size",    "--pool-idle-timeout",
                        "--connect-ports",  "--allow-hosts",  "--block-private",
                        "--log-level",      "--help"}) {
        INFO(option);
        CHECK(help.find(option) != std::string::npos);
    }
}

TEST_CASE("max-stale-on-error is parsed", "[config]") {
    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK(defaults.config->cache.max_stale_on_error == std::chrono::seconds{86400});

    auto disabled = parse({"http_proxy", "--max-stale-on-error", "0"});
    REQUIRE(disabled.config);
    CHECK(disabled.config->cache.max_stale_on_error == std::chrono::seconds{0});

    CHECK_FALSE(parse({"http_proxy", "--max-stale-on-error"}).config);
    CHECK_FALSE(parse({"http_proxy", "--max-stale-on-error", "-1"}).config);
}

TEST_CASE("header-timeout is parsed", "[config]") {
    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK(defaults.config->header_timeout == std::chrono::seconds{15});

    auto custom = parse({"http_proxy", "--header-timeout", "5"});
    REQUIRE(custom.config);
    CHECK(custom.config->header_timeout == std::chrono::seconds{5});

    CHECK_FALSE(parse({"http_proxy", "--header-timeout", "0"}).config);
    CHECK_FALSE(parse({"http_proxy", "--header-timeout"}).config);
}

TEST_CASE("client admission options are parsed", "[config]") {
    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK(defaults.config->clients.allowed_clients.empty());
    CHECK(defaults.config->clients.max_per_client == 0);

    auto custom =
        parse({"http_proxy", "--allow-clients", "10.0.0.0/8, ::1", "--max-connections-per-client", "4"});
    REQUIRE(custom.config);
    REQUIRE(custom.config->clients.allowed_clients.size() == 2);
    CHECK(custom.config->clients.allowed_clients[0].prefix == 8);
    CHECK(custom.config->clients.allowed_clients[1].address.to_string() == "::1");
    CHECK(custom.config->clients.max_per_client == 4);

    CHECK_FALSE(parse({"http_proxy", "--allow-clients", "10.0.0.0/40"}).config);
    CHECK_FALSE(parse({"http_proxy", "--allow-clients", "localhost"}).config);
    CHECK_FALSE(parse({"http_proxy", "--allow-clients", ","}).config);
    CHECK_FALSE(parse({"http_proxy", "--max-connections-per-client", "-1"}).config);
    CHECK_FALSE(parse({"http_proxy", "--max-connections-per-client", "2000"}).config);
}

TEST_CASE("auth-file and stats access are parsed", "[config]") {
    const std::string path = "config-test-credentials.txt";
    std::ofstream(path) << "alice:secret\n";

    auto defaults = parse({"http_proxy"});
    REQUIRE(defaults.config);
    CHECK_FALSE(defaults.config->credentials.enabled());
    CHECK(defaults.config->stats_access == proxy::StatsAccess::Public);

    // With credentials the statistics require them, unless --stats says otherwise.
    auto with_auth = parse({"http_proxy", "--auth-file", path});
    REQUIRE(with_auth.config);
    CHECK(with_auth.config->credentials.entries == std::vector<std::string>{"alice:secret"});
    CHECK(with_auth.config->stats_access == proxy::StatsAccess::Authenticated);
    auto public_stats = parse({"http_proxy", "--stats", "on", "--auth-file", path});
    REQUIRE(public_stats.config);
    CHECK(public_stats.config->stats_access == proxy::StatsAccess::Public);

    auto off = parse({"http_proxy", "--stats=off"});
    REQUIRE(off.config);
    CHECK(off.config->stats_access == proxy::StatsAccess::Off);

    CHECK_FALSE(parse({"http_proxy", "--stats", "auth"}).config);  // needs --auth-file
    CHECK_FALSE(parse({"http_proxy", "--stats", "maybe"}).config);
    CHECK_FALSE(parse({"http_proxy", "--auth-file", "/nonexistent/credentials"}).config);
    CHECK_FALSE(parse({"http_proxy", "--auth-file"}).config);
    std::remove(path.c_str());
}