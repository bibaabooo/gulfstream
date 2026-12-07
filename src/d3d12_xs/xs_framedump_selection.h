#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace xs::dump {
inline bool number(std::wstring_view word, unsigned radix, uint64_t& out) {
    if (radix == 16 && (word.starts_with(L"0x") || word.starts_with(L"0X"))) word.remove_prefix(2);
    out = 0;
    if (word.empty()) return false;
    for (const wchar_t c : word) {
        const unsigned digit = c >= L'0' && c <= L'9' ? c - L'0' :
            c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : 16;
        if (digit >= radix || out > (UINT64_MAX - digit) / radix) return false;
        out = out * radix + digit;
    }
    return true;
}

template<class Parse> bool csv(std::wstring_view words, Parse parse) {
    if (words.empty()) return true;
    for (;;) {
        const size_t comma = words.find(L',');
        auto word = words.substr(0, comma);
        const size_t begin = word.find_first_not_of(L" \t"), end = word.find_last_not_of(L" \t");
        if (begin == std::wstring_view::npos || !parse(word.substr(begin, end - begin + 1))) return false;
        if (comma == std::wstring_view::npos) return true;
        words.remove_prefix(comma + 1);
    }
}

inline bool hex_list(std::wstring_view spec, std::vector<uint64_t>& out) {
    std::vector<uint64_t> keys;
    if (!csv(spec, [&](auto token) {
        uint64_t key;
        if (!number(token, 16, key) || !key) return false;
        keys.push_back(key);
        return true;
    })) return false;
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    out = std::move(keys);
    return true;
}

struct Selection {
    std::vector<std::pair<uint64_t, uint64_t>> lists;
    std::vector<uint64_t> programs, addresses;

    bool list(uint64_t index) const {
        return lists.empty() || std::any_of(lists.begin(), lists.end(), [=](auto span) {
            return index >= span.first && index <= span.second;
        });
    }
    bool program(uint64_t key) const { return programs.empty() || std::binary_search(programs.begin(), programs.end(), key); }
    bool target(uint64_t address) const {
        return addresses.empty() || std::binary_search(addresses.begin(), addresses.end(), address);
    }
    bool parse_lists(std::wstring_view spec) {
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        if (!csv(spec, [&](auto token) {
            const size_t dash = token.find(L'-');
            uint64_t first, last;
            if (!number(token.substr(0, dash), 10, first)) return false;
            last = first;
            if (dash != std::wstring_view::npos && (!number(token.substr(dash + 1), 10, last) || first > last)) return false;
            ranges.emplace_back(first, last);
            return true;
        })) return false;
        lists = std::move(ranges);
        return true;
    }
};

// A buffer view the device module writes as a dword view without a stride of its own (translator 118, xs_dword_view.h
// dword_origin): the raw flag, or a view of R32_TYPELESS (39) without a stride, placed or created (a typeless "typed"
// view reads 32-bit words). Structured views are dword views too (judged by their bytes in xs_framedump.cpp fits).
inline bool host_raw(bool raw_flag, bool placed, uint32_t format, uint32_t stride) {
    (void)placed;
    return raw_flag || (format == 39 && !stride);
}
// A constant buffer view the title writes in place (its first 16 bytes; no device call, so the dump's record of device
// writes for the entry is older): the console form is {address + stride tag, format tag + size / 16} (the SDK's
// D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE / _FORMAT, passed in; xs_cbv_words.h native_cbv tests the same
// bits). Gives the view's address and size in bytes.
inline bool inplace_cbv(const uint32_t* w, uint64_t stride_tag, uint64_t format_tag, uint64_t* address, uint64_t* bytes) {
    if (w[3] != uint32_t(format_tag >> 32) || (w[1] >> 16) != uint32_t(stride_tag >> 48)) return false;
    const uint64_t a = w[0] | uint64_t(w[1]) << 32, f = w[2] | uint64_t(w[3]) << 32;
    *address = a - stride_tag;
    *bytes = (f - format_tag) << 4;
    return true;
}

// Sorted unique rows at the midpoint of each eighth pair. Short textures are read in full.
inline unsigned sample_row(unsigned height, unsigned index) {
    return height <= 4 ? index : static_cast<unsigned>(uint64_t(height) * (2 * index + 1) / 8);
}
}  // namespace xs::dump
