#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace proxy::util {

    // Decodes standard base64 (RFC 4648 §4). Padding is optional, but when
    // present it must be correct. Returns nullopt for any invalid input.
    inline std::optional<std::string> decode_base64(std::string_view in) {
        auto value_of = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        };

        if (in.size() % 4 == 0 && !in.empty()) {
            if (in.back() == '=') in.remove_suffix(1);
            if (in.back() == '=') in.remove_suffix(1);
        }
        if (in.size() % 4 == 1) return std::nullopt;

        std::string out;
        out.reserve(in.size() * 3 / 4);
        std::uint32_t buffer = 0;
        int bits = 0;
        for (char c : in) {
            int v = value_of(c);
            if (v < 0) return std::nullopt;
            buffer = (buffer << 6) | static_cast<std::uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((buffer >> bits) & 0xff));
            }
        }
        // Leftover bits of the last group must be zero (canonical encoding).
        if (bits > 0 && (buffer & ((1u << bits) - 1)) != 0) return std::nullopt;
        return out;
    }

    inline std::string encode_base64(std::string_view in) {
        static constexpr char kAlphabet[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((in.size() + 2) / 3 * 4);
        std::size_t i = 0;
        for (; i + 2 < in.size(); i += 3) {
            auto n = (std::uint32_t{static_cast<unsigned char>(in[i])} << 16) |
                     (std::uint32_t{static_cast<unsigned char>(in[i + 1])} << 8) |
                     std::uint32_t{static_cast<unsigned char>(in[i + 2])};
            out += kAlphabet[(n >> 18) & 63];
            out += kAlphabet[(n >> 12) & 63];
            out += kAlphabet[(n >> 6) & 63];
            out += kAlphabet[n & 63];
        }
        if (i < in.size()) {
            auto n = std::uint32_t{static_cast<unsigned char>(in[i])} << 16;
            if (i + 1 < in.size()) n |= std::uint32_t{static_cast<unsigned char>(in[i + 1])} << 8;
            out += kAlphabet[(n >> 18) & 63];
            out += kAlphabet[(n >> 12) & 63];
            out += i + 1 < in.size() ? kAlphabet[(n >> 6) & 63] : '=';
            out += '=';
        }
        return out;
    }

}  // namespace proxy::util