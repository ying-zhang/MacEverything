#include "StringUtils.h"
#include "SIMDSearch.h"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <CoreFoundation/CoreFoundation.h>

namespace me {

static bool isAsciiText(std::string_view s) {
    for (unsigned char c : s) {
        if (c >= 128) return false;
    }
    return true;
}

std::string toLower(const std::string& s) {
    // ASCII fast-path — skip CoreFoundation for pure-ASCII strings
    // (>95% of filenames on typical systems). Uses NEON SIMD on ARM64.
    if (isAsciiText(s)) {
        std::string result = s;
        simdToLowerAscii(result.data(), result.size());
        return result;
    }

    // Unicode-aware lowercasing via CoreFoundation (non-ASCII only)
    CFStringRef cfStr = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
        kCFStringEncodingUTF8, false);
    if (!cfStr) {
        std::string result(s.size(), '\0');
        for (size_t i = 0; i < s.size(); i++)
            result[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
        return result;
    }
    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, cfStr);
    CFRelease(cfStr);
    CFLocaleRef stableLocale = CFLocaleCreate(kCFAllocatorDefault, CFSTR("en_US_POSIX"));
    CFStringLowercase(mutable_, stableLocale);
    if (stableLocale) CFRelease(stableLocale);

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string result(static_cast<size_t>(maxBuf), '\0');
    CFStringGetCString(mutable_, result.data(), maxBuf, kCFStringEncodingUTF8);
    CFRelease(mutable_);
    result.resize(std::strlen(result.c_str()));
    return result;
}

static std::string normalizeCF(const std::string& s, CFStringNormalizationForm form) {
    if (s.empty() || isAsciiText(s)) return s;

    CFStringRef cfStr = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
        kCFStringEncodingUTF8, false);
    if (!cfStr) return s;

    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, cfStr);
    CFRelease(cfStr);
    if (!mutable_) return s;

    CFStringNormalize(mutable_, form);

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string result(static_cast<size_t>(maxBuf), '\0');
    if (!CFStringGetCString(mutable_, result.data(), maxBuf, kCFStringEncodingUTF8)) {
        CFRelease(mutable_);
        return s;
    }
    CFRelease(mutable_);
    result.resize(std::strlen(result.c_str()));
    return result;
}

// Use full Unicode case folding for candidate generation. Lowercasing alone
// misses expansions such as ß → ss and context-dependent Greek sigma.
std::string literalSearchKey(std::string_view text) {
    if (isAsciiText(text)) {
        std::string result(text);
        simdToLowerAscii(result.data(), result.size());
        return result;
    }
    CFStringRef source = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(text.data()), static_cast<CFIndex>(text.size()),
        kCFStringEncodingUTF8, false);
    if (!source) {
        std::string result(text);
        simdToLowerAscii(result.data(), result.size());
        return result;
    }
    CFMutableStringRef folded = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, source);
    CFRelease(source);
    if (!folded) return std::string(text);
    CFStringNormalize(folded, kCFStringNormalizationFormD);
    CFStringFold(folded, kCFCompareCaseInsensitive, nullptr);
    CFStringNormalize(folded, kCFStringNormalizationFormC);

    const CFRange range = CFRangeMake(0, CFStringGetLength(folded));
    CFIndex size = 0;
    CFStringGetBytes(folded, range, kCFStringEncodingUTF8, 0, false, nullptr, 0, &size);
    std::string result(static_cast<size_t>(size), '\0');
    CFStringGetBytes(folded, range, kCFStringEncodingUTF8, 0, false,
        reinterpret_cast<UInt8*>(result.data()), size, nullptr);
    CFRelease(folded);
    return result;
}

std::optional<LiteralMatch> findCaseInsensitiveLiteral(std::string_view text,
    std::string_view keyword, std::string_view keywordKey) {
    if (keywordKey.empty()) return std::nullopt;
    auto findFoldedBytes = [&]() -> std::optional<LiteralMatch> {
        std::string folded(text);
        simdToLowerAscii(folded.data(), folded.size());
        const auto offset = simdFind(folded.data(), folded.size(), keywordKey.data(), keywordKey.size());
        if (offset >= folded.size()) return std::nullopt;
        return LiteralMatch{offset, keywordKey.size()};
    };
    if (isAsciiText(text)) return findFoldedBytes();

    auto makeString = [](std::string_view utf8) {
        return CFStringCreateWithBytes(kCFAllocatorDefault,
            reinterpret_cast<const UInt8*>(utf8.data()), static_cast<CFIndex>(utf8.size()),
            kCFStringEncodingUTF8, false);
    };
    const auto haystack = makeString(text);
    const auto needle = makeString(keyword);
    if (!haystack || !needle) {
        if (haystack) CFRelease(haystack);
        if (needle) CFRelease(needle);
        if (isAsciiText(keyword)) return findFoldedBytes();
        return std::nullopt;
    }

    const CFIndex end = CFStringGetLength(haystack);
    CFIndex start = 0;
    std::optional<LiteralMatch> result;
    CFRange found{};
    while (start < end && CFStringFindWithOptions(haystack, needle, CFRangeMake(start, end - start),
           kCFCompareCaseInsensitive | kCFCompareNonliteral, &found)) {
        CFIndex offset = 0, length = 0;
        CFStringGetBytes(haystack, CFRangeMake(0, found.location),
            kCFStringEncodingUTF8, 0, false, nullptr, 0, &offset);
        CFStringGetBytes(haystack, found, kCFStringEncodingUTF8, 0, false, nullptr, 0, &length);
        if (literalSearchKey(text.substr(offset, length)) == keywordKey) {
            result = LiteralMatch{static_cast<size_t>(offset), static_cast<size_t>(length)};
            break;
        }
        start = found.location + std::max<CFIndex>(1, found.length);
    }
    CFRelease(needle);
    CFRelease(haystack);
    return result;
}

/// Decode UTF-8 into UTF-32 code points. Invalid sequences become U+FFFD.
static std::vector<uint32_t> utf8ToCodePoints(const std::string& s) {
    std::vector<uint32_t> cps;
    cps.reserve(s.size());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        int extra = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c >> 5) == 0x06) {
            cp = c & 0x1F; extra = 1;
        } else if ((c >> 4) == 0x0E) {
            cp = c & 0x0F; extra = 2;
        } else if ((c >> 3) == 0x1E) {
            cp = c & 0x07; extra = 3;
        } else {
            cps.push_back(0xFFFD); i++; continue;
        }
        if (i + static_cast<size_t>(extra) >= n) { cps.push_back(0xFFFD); break; }
        bool ok = true;
        for (int k = 1; k <= extra; k++) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { cps.push_back(0xFFFD); i++; continue; }
        cps.push_back(cp);
        i += static_cast<size_t>(extra) + 1;
    }
    return cps;
}

/// CJK ideograph test over full code points (includes Extension B–F).
static bool isCJKIdeograph32(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x20000 && cp <= 0x2FFFF) ||
           (cp >= 0x30000 && cp <= 0x323AF);
}

/// Transliterate one code point to its Mandarin pinyin initial (first ASCII
/// letter of the latin reading). Returns false when no reading is available.
static bool appendMandarinInitial32(uint32_t cp, std::string& out) {
    UniChar utf16[2];
    CFIndex n;
    if (cp > 0xFFFF) {
        cp -= 0x10000;
        utf16[0] = static_cast<UniChar>(0xD800 + (cp >> 10));
        utf16[1] = static_cast<UniChar>(0xDC00 + (cp & 0x3FF));
        n = 2;
    } else {
        utf16[0] = static_cast<UniChar>(cp);
        n = 1;
    }
    CFStringRef single = CFStringCreateWithCharacters(kCFAllocatorDefault, utf16, n);
    if (!single) return false;

    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, single);
    CFRelease(single);
    if (!mutable_) return false;

    if (!CFStringTransform(mutable_, nullptr, kCFStringTransformMandarinLatin, false)) {
        CFRelease(mutable_);
        return false;
    }
    CFStringTransform(mutable_, nullptr, kCFStringTransformStripDiacritics, false);

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string latin(static_cast<size_t>(maxBuf), '\0');
    if (!CFStringGetCString(mutable_, latin.data(), maxBuf, kCFStringEncodingUTF8)) {
        CFRelease(mutable_);
        return false;
    }
    CFRelease(mutable_);
    latin.resize(std::strlen(latin.c_str()));

    for (unsigned char c : latin) {
        if (std::isalpha(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            return true;
        }
    }
    return false;
}

/// Encode one code point back to UTF-8 and append it. Used as a fallback when a
/// CJK ideograph has no pinyin reading (e.g. rare Extension A characters Core
/// Foundation cannot transliterate): keeping the original character avoids
/// silently dropping it from the key and preserves key length.
static void appendUtf8(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

/// Common polyphonic words where a per-character transliteration picks the wrong
/// reading. Values are the correct pinyin initials for the whole word.
static const std::vector<std::pair<std::vector<uint32_t>, std::string>>&
polyphonicWords() {
    static const std::vector<std::pair<std::vector<uint32_t>, std::string>> words = [] {
        static const std::unordered_map<std::string, std::string> m = {
            {"重庆","cq"}, {"长城","cc"}, {"长江","cj"}, {"长期","cq"}, {"长征","cz"},
            {"长度","cd"}, {"重复","cf"}, {"重新","cx"}, {"重阳","cy"},
            {"音乐","yy"}, {"乐曲","yq"}, {"乐器","yq"}, {"乐队","yd"},
            {"银行","yh"}, {"行业","hy"}, {"行长","hz"},
            {"调整","tz"}, {"调节","tj"}, {"空调","kt"}, {"调查","dc"},
            {"睡觉","sj"}, {"校对","jd"},
            {"便宜","py"},
            {"西藏","xz"}, {"藏族","zz"}, {"宝藏","bz"},
            {"处理","cl"}, {"了解","lj"}, {"归还","gh"}, {"曾经","cj"},
        };
        std::vector<std::pair<std::vector<uint32_t>, std::string>> out;
        out.reserve(m.size());
        for (const auto& kv : m) out.emplace_back(utf8ToCodePoints(kv.first), kv.second);
        // Deterministic order independent of std::hash iteration order: longest
        // first, then by code point sequence. Longest-first also makes the
        // matcher prefer the most specific word if overlapping entries are
        // ever added.
        std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) {
                if (a.first.size() != b.first.size())
                    return a.first.size() > b.first.size();
                if (a.first != b.first) return a.first < b.first;
                return a.second < b.second;
            });
        return out;
    }();
    return words;
}

std::string normalizeNFC(const std::string& s) {
    return normalizeCF(s, kCFStringNormalizationFormC);
}

std::string normalizeNFD(const std::string& s) {
    return normalizeCF(s, kCFStringNormalizationFormD);
}

std::string mandarinInitialsKey(const std::string& s) {
    if (s.empty() || isAsciiText(s)) return {};

    // NFKC folds full-width forms and the subset of CJK compatibility
    // ideographs that have a compatibility decomposition, so CoreFoundation can
    // transliterate those. Compatibility ideographs without a decomposition
    // (e.g. U+FA11) and rare Extension A characters do not fold; the loop below
    // keeps them via the raw-code-point fallback instead of dropping them.
    std::string norm = normalizeCF(s, kCFStringNormalizationFormKC);
    std::vector<uint32_t> cps = utf8ToCodePoints(norm);

    bool hasCJK = false;
    for (uint32_t cp : cps) {
        if (isCJKIdeograph32(cp)) { hasCJK = true; break; }
    }
    if (!hasCJK) return {};

    std::string result;
    result.reserve(cps.size());
    const auto& words = polyphonicWords();

    size_t i = 0;
    while (i < cps.size()) {
        bool matched = false;
        for (const auto& w : words) {
            const auto& wcps = w.first;
            if (i + wcps.size() > cps.size()) continue;
            if (std::equal(wcps.begin(), wcps.end(),
                           cps.begin() + static_cast<std::ptrdiff_t>(i))) {
                result += w.second;
                i += wcps.size();
                matched = true;
                break;
            }
        }
        if (matched) continue;

        uint32_t cp = cps[i];
        if (isCJKIdeograph32(cp)) {
            if (!appendMandarinInitial32(cp, result)) {
                // No pinyin reading available (e.g. Extension A chars CF cannot
                // transliterate). Keep the original character rather than drop it.
                appendUtf8(cp, result);
            }
        } else if (cp < 128 && std::isalnum(static_cast<int>(cp))) {
            result.push_back(static_cast<char>(std::tolower(static_cast<int>(cp))));
        }
        i++;
    }
    return result;
}

} // namespace me
