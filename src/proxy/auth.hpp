#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace proxy {

    // Basic authentication (RFC 7617) against a list of "user:password" entries.
    struct Credentials {
        std::vector<std::string> entries;  // "user:password"

        bool enabled() const { return !entries.empty(); }
        // Whether an Authorization / Proxy-Authorization value ("Basic <base64>")
        // carries one of the entries. Comparisons take time independent of where
        // the supplied credentials differ.
        bool check(std::string_view header_value) const;
    };

    // Reads a credentials file: one "user:password" per line; blank lines and
    // lines starting with '#' are ignored. The password may contain ':'. On
    // failure returns false and sets `error`.
    bool load_credentials(const std::string& path, Credentials& out, std::string& error);

}  // namespace proxy