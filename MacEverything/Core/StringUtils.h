#pragma once
#include <string>
#include <string_view>
#include <optional>

namespace me {
/// Case-insensitive lowercasing: ASCII fast-path + CoreFoundation Unicode fallback.
std::string toLower(const std::string& s);

/// Unicode normalization helpers. ASCII strings are returned unchanged.
std::string normalizeNFC(const std::string& s);
std::string normalizeNFD(const std::string& s);

/// Canonically normalized Unicode case-fold key for literal search.
std::string literalSearchKey(std::string_view text);

struct LiteralMatch {
    size_t offset;
    size_t length;
};

/// Find a complete match in the original text and return its UTF-8 byte span.
/// A character that expands under folding must match in its entirety.
std::optional<LiteralMatch> findCaseInsensitiveLiteral(std::string_view text,
    std::string_view keyword, std::string_view keywordKey);

/// Build a compact search key for Chinese filenames: Han characters become
/// Mandarin pinyin initials, while existing ASCII alphanumeric runs are kept.
/// Example: "重要File" -> "zyfile". Returns empty for pure-ASCII input.
std::string mandarinInitialsKey(const std::string& s);
}
