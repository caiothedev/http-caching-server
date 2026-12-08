#include "proxy/auth.hpp"

#include <fstream>

#include "util/base64.hpp"
#include "util/strings.hpp"

namespace proxy {

    namespace {

        // Constant-time comparison for equal-length inputs; the length itself is
        // not secret enough to hide.
        bool equal_constant_time(std::string_view a, std::string_view b) {
            if (a.size() != b.size()) return false;
            unsigned char diff = 0;
            for (std::size_t i = 0; i < a.size(); ++i) {
                diff |= static_cast<unsigned char>(a[i] ^ b[i]);
            }
            return diff == 0;
        }

    }  // namespace

    bool Credentials::check(std::string_view header_value) const {
        auto value = util::trim(header_value);
        auto space = value.find(' ');
        if (space == std::string_view::npos || !util::iequals(value.substr(0, space), "Basic")) return false;
        auto decoded = util::decode_base64(util::trim(value.substr(space + 1)));
        if (!decoded || decoded->find(':') == std::string::npos) return false;

        // Check every entry, so the time taken does not reveal which one matched.
        bool match = false;
        for (const auto& entry : entries) match = equal_constant_time(*decoded, entry) || match;
        return match;
    }

    bool load_credentials(const std::string& path, Credentials& out, std::string& error) {
        std::ifstream in(path);
        if (!in) {
            error = "cannot read " + path;
            return false;
        }
        out.entries.clear();
        std::string line;
        int number = 0;
        while (std::getline(in, line)) {
            ++number;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto trimmed = util::trim(line);
            if (trimmed.empty() || trimmed.front() == '#') continue;
            auto colon = line.find(':');
            if (colon == std::string::npos || colon == 0) {
                error = path + ":" + std::to_string(number) + ": expected user:password";
                return false;
            }
            for (unsigned char c : line) {
                if (c < 0x20 || c == 0x7f) {
                    error = path + ":" + std::to_string(number) + ": control character in credentials";
                    return false;
                }
            }
            out.entries.push_back(line);
        }
        if (out.entries.empty()) {
            error = path + ": no credentials";
            return false;
        }
        return true;
    }

}  // namespace proxy