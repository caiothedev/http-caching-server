#include <cstdio>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "proxy/auth.hpp"
#include "util/base64.hpp"

namespace {
    // A credentials file removed at the end of the test.
    struct TempFile {
        explicit TempFile(const std::string& content) {
            path = "auth-test-" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ".txt";
            std::ofstream(path) << content;
        }
        ~TempFile() { std::remove(path.c_str()); }
        std::string path;
    };

    std::string basic(const std::string& user_pass) {
        return "Basic " + proxy::util::encode_base64(user_pass);
    }
}  // namespace

TEST_CASE("base64 round-trips and rejects malformed input", "[auth]") {
    using proxy::util::decode_base64;
    using proxy::util::encode_base64;
    CHECK(encode_base64("") == "");
    CHECK(encode_base64("f") == "Zg==");
    CHECK(encode_base64("fo") == "Zm8=");
    CHECK(encode_base64("foo") == "Zm9v");
    CHECK(encode_base64("Aladdin:open sesame") == "QWxhZGRpbjpvcGVuIHNlc2FtZQ==");
    CHECK(decode_base64("QWxhZGRpbjpvcGVuIHNlc2FtZQ==") == std::optional<std::string>("Aladdin:open sesame"));
    CHECK(decode_base64("Zm8") == std::optional<std::string>("fo"));  // padding is optional
    for (auto bad : {"Zm9v!", "Z", "Zm=8", "Zh==", "Zm9v===", "Zm 9v"}) {
        INFO(bad);
        CHECK_FALSE(decode_base64(bad));
    }
    std::string binary("\x00\xff\x10:\x80", 5);
    CHECK(decode_base64(encode_base64(binary)) == std::optional<std::string>(binary));
}

TEST_CASE("Basic credentials are checked against every entry", "[auth]") {
    proxy::Credentials creds;
    CHECK_FALSE(creds.enabled());
    creds.entries = {"alice:secret", "bob:pa:ss"};
    CHECK(creds.enabled());

    CHECK(creds.check(basic("alice:secret")));
    CHECK(creds.check(basic("bob:pa:ss")));
    CHECK(creds.check("basic   " + proxy::util::encode_base64("alice:secret") +
                      "  "));  // scheme is case-insensitive
    CHECK_FALSE(creds.check(basic("alice:wrong")));
    CHECK_FALSE(creds.check(basic("alice:secret ")));
    CHECK_FALSE(creds.check(basic("carol:secret")));
    CHECK_FALSE(creds.check(basic("alicesecret")));
    CHECK_FALSE(creds.check("Bearer " + proxy::util::encode_base64("alice:secret")));
    CHECK_FALSE(creds.check("Basic not-base64!"));
    CHECK_FALSE(creds.check(""));
}

TEST_CASE("credentials files are parsed line by line", "[auth]") {
    TempFile file("# proxy users\r\nalice:secret\r\n\n  # indented comment\nbob:pa:ss\n");
    proxy::Credentials creds;
    std::string error;
    REQUIRE(proxy::load_credentials(file.path, creds, error));
    CHECK(creds.entries == std::vector<std::string>{"alice:secret", "bob:pa:ss"});

    for (auto bad : {"no-colon\n", ":password-without-user\n", "# only comments\n", "alice:sec\x01ret\n"}) {
        INFO(bad);
        TempFile invalid(bad);
        CHECK_FALSE(proxy::load_credentials(invalid.path, creds, error));
        CHECK_FALSE(error.empty());
    }
    CHECK_FALSE(proxy::load_credentials("/nonexistent/credentials", creds, error));
}