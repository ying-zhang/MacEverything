#include "SearchEngine.h"
#include "StringUtils.h"
#include "QueryParser.h"
#include "QueryTokenizer.h"
#include "QueryFilterParser.h"
#include "QueryNeedsAnalysis.h"
#include "ASTStructuredTransform.h"
#include "ASTGlobTransform.h"
#include "CompiledGlob.h"
#include "SIMDSearch.h"
#include "PostingListIntersection.h"
#include "Logger.h"
#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <unordered_map>
#include <chrono>
#include <re2/re2.h>
#include <re2/filtered_re2.h>
#include <functional>
#include <memory>
#include <thread>
#include <dispatch/dispatch.h>

// ---------------------------------------------------------------------------
// queryAdvanced: evaluate a parsed AST against the record set.
//
// Strategy:
// 1. Parse the query into an AST.
// 2. Extract best TERM for trigram pre-filtering.
// 3. Evaluate AST per-record: TERM=substring/glob, FILTER=structured filters,
//    AND/OR/NOT=boolean logic.
// 4. Score, sort, and return results.
//
// Supported FILTER types: ext:, size:, file:, folder:, type:, path:, nopath:,
// parent:, depth:, len:
// ---------------------------------------------------------------------------

namespace {

static uint16_t lowerPathInto(const char* data, uint16_t length, std::string& buffer) {
    bool ascii = true;
    for (uint16_t i = 0; i < length; ++i) {
        if (static_cast<unsigned char>(data[i]) >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        buffer.assign(data, length);
        me::simdToLowerAscii(buffer.data(), buffer.size());
    } else {
        buffer = me::toLower(std::string(data, length));
    }
    return static_cast<uint16_t>(std::min<size_t>(buffer.size(), UINT16_MAX));
}

/// Compare a numeric value against a filter's parsed operator and thresholds.
static bool compareNumeric(uint64_t val, CompareOp op, uint64_t v1, uint64_t v2) {
    switch (op) {
        case CompareOp::EQ:    return val == v1;
        case CompareOp::LT:    return val < v1;
        case CompareOp::LE:    return val <= v1;
        case CompareOp::GT:    return val > v1;
        case CompareOp::GE:    return val >= v1;
        case CompareOp::RANGE: return val >= v1 && val <= v2;
    }
    return false;
}

/// Extract lowercase file extension from name data.
/// Returns empty string_view if no extension found.
static std::string getExtLower(const char* nameData, uint16_t nameLen) {
    // Find last '.'
    int dotPos = -1;
    for (int i = static_cast<int>(nameLen) - 1; i >= 0; --i) {
        if (nameData[i] == '.') { dotPos = i; break; }
    }
    if (dotPos < 0 || dotPos == static_cast<int>(nameLen) - 1) return {};
    // nameData is already lowercase
    return std::string(nameData + dotPos + 1, nameLen - dotPos - 1);
}

/// Count '/' in path to determine depth.
static uint64_t computeDepth(const char* pathData, uint16_t pathLen) {
    uint64_t depth = 0;
    for (uint16_t i = 0; i < pathLen; ++i) {
        if (pathData[i] == '/') depth++;
    }
    return depth;
}

// globMatchImpl is now in CompiledGlob.h

/// Check if a character is a word boundary character (not alphanumeric).
/// Note: underscore '_' IS a boundary (consistent with Everything behavior).
static bool isWordBoundaryChar(char c) {
    return !std::isalnum(static_cast<unsigned char>(c));
}

/// Check if a substring match at position `pos` of length `len` within `text`
/// (total length `textLen`) is a whole-word match.
static bool isWholeWordMatch(const char* text, size_t textLen,
                             size_t pos, size_t len) {
    // Check left boundary: must be start of string or preceded by non-word char
    if (pos > 0 && !isWordBoundaryChar(text[pos - 1])) return false;
    // Check right boundary: must be end of string or followed by non-word char
    size_t end = pos + len;
    if (end < textLen && !isWordBoundaryChar(text[end])) return false;
    return true;
}

static bool anchoredNameMatch(const char* candidate, size_t candidateLen,
                              const std::string& needle,
                              PathSegmentKind kind) {
    if (!candidate) return false;
    const size_t needleLen = needle.size();
    if (needleLen == 0) return true;
    if (candidateLen < needleLen) return false;

    switch (kind) {
        case PathSegmentKind::PREFIX:
            return std::memcmp(candidate, needle.data(), needleLen) == 0;
        case PathSegmentKind::SUFFIX:
            return std::memcmp(candidate + candidateLen - needleLen,
                               needle.data(), needleLen) == 0;
        case PathSegmentKind::EXACT:
            return candidateLen == needleLen &&
                   std::memcmp(candidate, needle.data(), needleLen) == 0;
        case PathSegmentKind::SUBSTRING:
            return me::simdContains(candidate, candidateLen, needle.data(), needleLen);
    }
    return false;
}

static bool isAsciiAlphaNumericQuery(const std::string& s) {
    if (s.empty()) return false;
    bool hasAlpha = false;
    for (unsigned char c : s) {
        if (std::isalpha(c)) {
            hasAlpha = true;
            continue;
        }
        if (std::isdigit(c)) continue;
        return false;
    }
    return hasAlpha;
}

/// Pre-compiled regex cache, keyed by QueryNode pointer.
/// Uses RE2 for guaranteed linear-time matching (no backtracking).
using RegexCache = std::unordered_map<const QueryNode*, std::unique_ptr<re2::RE2>>;

/// Collect all REGEX TERM nodes from the AST for pre-compilation.
static void collectRegexNodes(const QueryNode& node, std::vector<const QueryNode*>& out) {
    if (node.type == QueryNodeType::TERM && node.mode == MatchMode::REGEX) {
        out.push_back(&node);
    }
    for (auto& child : node.children) {
        collectRegexNodes(*child, out);
    }
}

/// Clone RegexCache for each thread to avoid RE2 DFA mutex contention.
/// RE2's lazy DFA construction uses internal mutexes; sharing one RE2 object
/// across threads causes severe contention (measured: 12T 6x slower than 1T).
/// Per-thread clones eliminate this, yielding ~3.8x MT speedup.
static std::vector<RegexCache> cloneRegexCachePerThread(
    const RegexCache& src, unsigned numThreads) {
    std::vector<RegexCache> perThread(numThreads);
    if (src.empty()) return perThread;
    for (unsigned t = 0; t < numThreads; t++) {
        for (const auto& [nodePtr, re] : src) {
            re2::RE2::Options opts;
            opts.set_case_sensitive(re->options().case_sensitive());
            opts.set_log_errors(false);
            perThread[t].emplace(nodePtr,
                std::make_unique<re2::RE2>(re->pattern(), opts));
        }
    }
    return perThread;
}

/// Evaluate a FILTER node against a single record (SoA fields).
/// When called from the pure-filter SoA fast path, nameData and pathData are nullptr —
/// string-based filters short-circuit (return true) since isPureFilter() guarantees
/// the query contains no string filters.
static bool evalFilter(const QueryNode& node,
                       uint8_t recType, uint64_t recSize, time_t recModTime,
                       const char* nameData, uint16_t nameLen,
                       const char* pathData, uint16_t pathLen,
                       std::vector<char>& pathBuf) {
    if (!node.filterValid) return false;
    const auto& name = node.filterName;

    // __pathseg: internal filter — structured path segment matching
    if (name == "__pathseg") {
        if (!nameData || !pathData) return true;
        return SearchEngine::pathSegmentsMatch(
            std::string_view(pathData, pathLen), node.pathSegments);
    }

    // ext: — match file extension (requires name data)
    if (name == "ext") {
        if (!nameData) return true;
        std::string ext = getExtLower(nameData, nameLen);
        if (ext.empty()) return false;
        for (auto& e : node.extList) {
            if (ext == e) return true;
        }
        return false;
    }

    // size: — compare file size
    if (name == "size") {
        return compareNumeric(recSize, node.op, node.numVal1, node.numVal2);
    }

    // file: — match files only
    if (name == "file") {
        return recType == 1; // 1=file
    }

    // folder: — match directories only
    if (name == "folder") {
        return recType == 2; // 2=dir
    }

    // type: — shorthand for file/folder
    if (name == "type") {
        if (node.filterArg == "file") return recType == 1;
        if (node.filterArg == "folder" || node.filterArg == "dir") return recType == 2;
        return false;
    }

    // path: — path must contain substring (case insensitive, requires path data)
    if (name == "path") {
        if (!nameData || !pathData) return true;
        // Build full path: pathData + '/' + nameData
        size_t fullLen = static_cast<size_t>(pathLen) + 1 + nameLen;
        if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
        memcpy(pathBuf.data(), pathData, pathLen);
        pathBuf[pathLen] = '/';
        memcpy(pathBuf.data() + pathLen + 1, nameData, nameLen);
        return me::simdContains(pathBuf.data(), fullLen,
                                node.filterArg.data(), node.filterArg.size());
    }

    // nopath: — path must NOT contain substring (requires path data)
    if (name == "nopath") {
        if (!nameData || !pathData) return true;
        size_t fullLen = static_cast<size_t>(pathLen) + 1 + nameLen;
        if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
        memcpy(pathBuf.data(), pathData, pathLen);
        pathBuf[pathLen] = '/';
        memcpy(pathBuf.data() + pathLen + 1, nameData, nameLen);
        return !me::simdContains(pathBuf.data(), fullLen,
                                 node.filterArg.data(), node.filterArg.size());
    }

    // parent: — direct parent path must match exactly (requires path data)
    if (name == "parent") {
        if (!pathData) return true;
        // filterArg is lowercased; pathData is already lowercased
        std::string pathStr(pathData, pathLen);
        return pathStr == node.filterArg;
    }

    // depth: — directory depth (count of '/' in full path, requires path data)
    if (name == "depth") {
        if (!pathData) return true;
        uint64_t depth = computeDepth(pathData, pathLen);
        return compareNumeric(depth, node.op, node.numVal1, node.numVal2);
    }

    // len: — filename length (requires name data)
    if (name == "len") {
        if (!nameData) return true;
        return compareNumeric(static_cast<uint64_t>(nameLen), node.op,
                              node.numVal1, node.numVal2);
    }

    // dm: / datemodified: — modification date filter
    if (name == "dm" || name == "datemodified") {
        return compareNumeric(static_cast<uint64_t>(recModTime), node.op,
                              node.numVal1, node.numVal2);
    }

    // dc: / datecreated: — creation date (uses modTime as fallback since
    // FileRecord doesn't store birthtime yet)
    if (name == "dc" || name == "datecreated") {
        return compareNumeric(static_cast<uint64_t>(recModTime), node.op,
                              node.numVal1, node.numVal2);
    }

    // da: / dateaccessed: — access date (uses modTime as fallback)
    if (name == "da" || name == "dateaccessed") {
        return compareNumeric(static_cast<uint64_t>(recModTime), node.op,
                              node.numVal1, node.numVal2);
    }

    // Unknown filter — reject (prevents typos like szie: from silently matching all)
    return false;
}

/// Evaluate a TERM node against a single record.
/// Returns true if the record's name or full path matches the term text.
/// nameData is lowercase (from namePool_), origNameData has original case (from origNamePool_).
/// pathData is lowercase, origPathData has original case (from pathPool_).
/// Returns false when nameData is nullptr (pure-filter SoA fast path).
static bool evalTerm(const QueryNode& node,
                     const char* nameData, uint16_t nameLen,
                     const char* pathData, uint16_t pathLen,
                     const char* pinyinData, uint16_t pinyinLen,
                     const char* origNameData, uint16_t origNameLen,
                     const char* origPathData, uint16_t origPathLen,
                     std::vector<char>& pathBuf,
                     const RegexCache& regexCache) {
    if (!nameData) return false; // SoA pure-filter path — no string data available
    switch (node.mode) {

    case MatchMode::SUBSTRING: {
        if (node.caseSensitive) {
            // Case-sensitive: compare against original-case name
            const auto& term = node.text;
            if (node.nameOnly && node.useNameKind) {
                return anchoredNameMatch(origNameData, origNameLen, term, node.nameKind);
            }
            // Check name
            if (me::simdContains(origNameData, origNameLen, term.data(), term.size())) return true;
            // Check full path (original case: origPath + "/" + origName)
            if (node.nameOnly) return false;
            size_t fullLen = static_cast<size_t>(origPathLen) + 1 + origNameLen;
            if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
            memcpy(pathBuf.data(), origPathData, origPathLen);
            pathBuf[origPathLen] = '/';
            memcpy(pathBuf.data() + origPathLen + 1, origNameData, origNameLen);
            return me::simdContains(pathBuf.data(), fullLen, term.data(), term.size());
        }
        // Case-insensitive (default): use lowercase nameData
        const auto& lower = node.textLower;
        if (node.nameOnly && node.useNameKind) {
            return anchoredNameMatch(nameData, nameLen, lower, node.nameKind);
        }
        if (me::simdContains(nameData, nameLen, lower.data(), lower.size())) {
            return true;
        }
        if (pinyinData && pinyinLen > 0 && isAsciiAlphaNumericQuery(lower) &&
            me::simdContains(pinyinData, pinyinLen, lower.data(), lower.size())) {
            return true;
        }
        // Skip full-path matching when nameOnly is set
        // (transformSlashTerms uses this for name-component terms)
        if (node.nameOnly) return false;
        size_t fullLen = static_cast<size_t>(pathLen) + 1 + nameLen;
        if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
        memcpy(pathBuf.data(), pathData, pathLen);
        pathBuf[pathLen] = '/';
        memcpy(pathBuf.data() + pathLen + 1, nameData, nameLen);
        return me::simdContains(pathBuf.data(), fullLen, lower.data(), lower.size());
    }

    case MatchMode::GLOB: {
        const auto& pattern = node.textLower;
        // If pattern contains '/', match against full path; otherwise name only
        if (pattern.find('/') != std::string::npos) {
            size_t fullLen = static_cast<size_t>(pathLen) + 1 + nameLen;
            if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
            memcpy(pathBuf.data(), pathData, pathLen);
            pathBuf[pathLen] = '/';
            memcpy(pathBuf.data() + pathLen + 1, nameData, nameLen);
            if (node.compiledGlob) {
                return compiledGlobMatch(*node.compiledGlob, pathBuf.data(), fullLen);
            }
            return globMatchImpl(pattern, pathBuf.data(), fullLen);
        }
        // Name-only glob: use pre-compiled fast path (zero-alloc)
        if (node.compiledGlob) {
            return compiledGlobMatch(*node.compiledGlob, nameData, nameLen);
        }
        return globMatchImpl(pattern, nameData, nameLen);
    }

    case MatchMode::REGEX: {
        auto it = regexCache.find(&node);
        if (it == regexCache.end()) return false;
        const char* regexNameData = node.caseSensitive ? origNameData : nameData;
        uint16_t regexNameLen = node.caseSensitive ? origNameLen : nameLen;
        const char* regexPathData = node.caseSensitive ? origPathData : pathData;
        uint16_t regexPathLen = node.caseSensitive ? origPathLen : pathLen;
        // Match against name using RE2 zero-copy StringPiece (no per-record allocation)
        re2::StringPiece sp(regexNameData, regexNameLen);
        if (RE2::PartialMatch(sp, *it->second)) return true;
        // If not nameOnly, also try full path match
        if (node.nameOnly) return false;
        size_t fullLen = static_cast<size_t>(regexPathLen) + 1 + regexNameLen;
        if (pathBuf.size() < fullLen) pathBuf.resize(fullLen * 2);
        memcpy(pathBuf.data(), regexPathData, regexPathLen);
        pathBuf[regexPathLen] = '/';
        memcpy(pathBuf.data() + regexPathLen + 1, regexNameData, regexNameLen);
        re2::StringPiece fullSp(pathBuf.data(), fullLen);
        return RE2::PartialMatch(fullSp, *it->second);
    }

    case MatchMode::WHOLEWORD: {
        const auto& lower = node.textLower;
        // Check in lowercase name
        std::string name(nameData, nameLen);
        for (size_t i = 0; i + lower.size() <= name.size(); ++i) {
            if (memcmp(name.data() + i, lower.data(), lower.size()) == 0) {
                if (isWholeWordMatch(name.data(), name.size(), i, lower.size()))
                    return true;
            }
        }
        return false;
    }

    case MatchMode::WHOLEFILENAME: {
        const auto& lower = node.textLower;
        // Entire filename must match
        if (nameLen == lower.size() &&
            memcmp(nameData, lower.data(), nameLen) == 0)
            return true;
        return false;
    }

    } // switch
    return false;
}

/// Recursively evaluate AST node against a single record.
static bool evalNode(const QueryNode& node,
                     uint8_t recType, uint64_t recSize, time_t recModTime,
                     const char* nameData, uint16_t nameLen,
                     const char* pathData, uint16_t pathLen,
                     const char* pinyinData, uint16_t pinyinLen,
                     const char* origNameData, uint16_t origNameLen,
                     const char* origPathData, uint16_t origPathLen,
                     std::vector<char>& pathBuf,
                     const RegexCache& regexCache) {
    switch (node.type) {
        case QueryNodeType::TERM:
            return evalTerm(node, nameData, nameLen, pathData, pathLen,
                            pinyinData, pinyinLen,
                            origNameData, origNameLen, origPathData, origPathLen,
                            pathBuf, regexCache);

        case QueryNodeType::AND:
            for (auto& child : node.children) {
                if (!evalNode(*child, recType, recSize, recModTime,
                              nameData, nameLen, pathData, pathLen,
                              pinyinData, pinyinLen,
                              origNameData, origNameLen, origPathData, origPathLen,
                              pathBuf, regexCache))
                    return false;
            }
            return true;

        case QueryNodeType::OR:
            for (auto& child : node.children) {
                if (evalNode(*child, recType, recSize, recModTime,
                             nameData, nameLen, pathData, pathLen,
                             pinyinData, pinyinLen,
                             origNameData, origNameLen, origPathData, origPathLen,
                             pathBuf, regexCache))
                    return true;
            }
            return false;

        case QueryNodeType::NOT:
            if (node.children.empty()) return true;
            // An invalid filter evaluates to false; NOT must not turn that into
            // "match everything" (invalid filters must not broaden results).
            if (node.children[0]->type == QueryNodeType::FILTER &&
                !node.children[0]->filterValid)
                return false;
            return !evalNode(*node.children[0], recType, recSize, recModTime,
                             nameData, nameLen, pathData, pathLen,
                             pinyinData, pinyinLen,
                             origNameData, origNameLen, origPathData, origPathLen,
                             pathBuf, regexCache);

        case QueryNodeType::FILTER:
            return evalFilter(node, recType, recSize, recModTime,
                              nameData, nameLen, pathData, pathLen, pathBuf);
    }
    return false;
}

/// Find the single best (longest) SUBSTRING TERM from the AND-level for trigram pre-filtering.
/// For OR queries we can't pre-filter (any branch might match), so return empty.
/// Skips __pathseg filter nodes and recurses into AND children.
/// Extract the best trigram key from a TERM node (SUBSTRING or GLOB mode).
static std::string termTrigramKey(const QueryNode& node) {
    if (node.mode == MatchMode::SUBSTRING) return node.textLower;
    if (node.mode == MatchMode::GLOB) {
        auto segs = extractLiteralSegments(node.textLower);
        std::string best;
        for (const auto& s : segs)
            if (s.size() >= 3 && s.size() > best.size()) best = s;
        return best;
    }
    return {};
}

static std::string bestTrigramTerm(const QueryNode& node) {
    if (node.type == QueryNodeType::TERM) {
        return termTrigramKey(node);
    }
    if (node.type == QueryNodeType::AND) {
        std::string best;
        for (auto& child : node.children) {
            if (child->type == QueryNodeType::TERM) {
                std::string t = termTrigramKey(*child);
                if (t.size() > best.size()) best = t;
            } else if (child->type == QueryNodeType::AND) {
                std::string t = bestTrigramTerm(*child);
                if (t.size() > best.size()) best = t;
            }
        }
        return best;
    }
    // OR, NOT, FILTER — can't reliably pre-filter
    return {};
}

/// Collect ALL trigram-worthy TERM keys from an AND node (for multi-word intersection).
static std::vector<std::string> allTrigramTerms(const QueryNode& node) {
    std::vector<std::string> result;
    if (node.type == QueryNodeType::TERM) {
        auto k = termTrigramKey(node);
        if (k.size() >= 3) result.push_back(std::move(k));
        return result;
    }
    if (node.type == QueryNodeType::AND) {
        for (auto& child : node.children) {
            if (child->type == QueryNodeType::TERM) {
                auto k = termTrigramKey(*child);
                if (k.size() >= 3) result.push_back(std::move(k));
            } else if (child->type == QueryNodeType::AND) {
                auto sub = allTrigramTerms(*child);
                result.insert(result.end(),
                    std::make_move_iterator(sub.begin()),
                    std::make_move_iterator(sub.end()));
            }
        }
    }
    return result;
}

/// Extract literal atoms from a regex pattern using RE2's FilteredRE2.
/// Returns lowercased, deduplicated atoms (min length 3) that RE2's own
/// AST parser determines are useful for pre-filtering.
/// Correctly handles alternation, character classes, and all regex constructs.
static std::vector<std::string> extractRegexLiteralsImpl(const std::string& pattern) {
    re2::FilteredRE2 fre2(3);  // min_atom_len = 3 (matches trigram minimum)
    re2::RE2::Options opts;
    opts.set_case_sensitive(false);
    opts.set_log_errors(false);
    int id;
    if (fre2.Add(pattern, opts, &id) != re2::RE2::NoError) {
        return {};
    }
    std::vector<std::string> atoms;
    fre2.Compile(&atoms);
    return atoms;
}

/// Collect regex literal substrings from all REGEX TERM nodes in the AST.
static std::vector<std::string> extractRegexLiteralsFromAST(const QueryNode& node) {
    std::vector<std::string> allLiterals;
    std::function<void(const QueryNode&)> collect = [&](const QueryNode& n) {
        if (n.type == QueryNodeType::TERM && n.mode == MatchMode::REGEX) {
            auto lits = extractRegexLiteralsImpl(n.text);
            allLiterals.insert(allLiterals.end(), lits.begin(), lits.end());
        }
        for (auto& child : n.children) collect(*child);
    };
    collect(node);
    return allLiterals;
}


/// Collect ALL SUBSTRING TERM texts from the AST for multi-term scoring.
/// Skips __pathseg filter nodes (path constraints, not scoring terms).
static void collectScoringTerms(const QueryNode& node, std::vector<std::string>& out) {
    if (node.type == QueryNodeType::TERM && node.mode == MatchMode::SUBSTRING) {
        out.push_back(node.textLower);
        return;
    }
    if (node.type == QueryNodeType::FILTER && node.filterName == "__pathseg") {
        return;
    }
    if (node.type == QueryNodeType::AND || node.type == QueryNodeType::OR) {
        for (auto& child : node.children) {
            collectScoringTerms(*child, out);
        }
    }
}

static std::vector<std::string> extractScoringTerms(const QueryNode& node) {
    std::vector<std::string> terms;
    collectScoringTerms(node, terms);
    return terms;
}

/// Compute per-term match quality: 0=exact, 1=prefix, 2=word-boundary, 3=substring.
static uint8_t termQuality(const char* nameData, uint16_t nameLen,
                           const char* termData, size_t termLen) {
    if (nameLen == termLen && memcmp(nameData, termData, nameLen) == 0)
        return 0; // exact
    if (nameLen >= termLen && memcmp(nameData, termData, termLen) == 0)
        return 1; // prefix
    size_t pos = me::simdFind(nameData, nameLen, termData, termLen);
    if (pos < nameLen) {
        if (pos > 0 && isWordBoundaryChar(nameData[pos - 1]))
            return 2; // word-boundary
    }
    return 3; // substring
}

/// Compute composite score for a match given multi-term analysis.
static uint32_t computeMultiTermScore(const char* nameData, uint16_t nameLen,
                                      const std::vector<std::string>& terms,
                                      uint32_t pathLen) {
    if (terms.empty())
        return SearchEngine::encodeScore(0, 0, pathLen);

    uint8_t missCount = 0;
    unsigned qualitySum = 0;
    for (auto& term : terms) {
        if (me::simdContains(nameData, nameLen, term.data(), term.size())) {
            qualitySum += termQuality(nameData, nameLen, term.data(), term.size());
        } else {
            missCount++;
            qualitySum += 3;
        }
    }
    uint8_t qs = static_cast<uint8_t>(std::min(qualitySum, 255u));
    return SearchEngine::encodeScore(missCount, qs, pathLen);
}

/// Extract the best (longest, >= 3 chars) path segment text from __pathseg filters in the AST.
/// Only looks in AND-level nodes (can't pre-filter OR branches).
static std::string bestPathSegTerm(const QueryNode& node) {
    if (node.type == QueryNodeType::FILTER && node.filterName == "__pathseg") {
        std::string best;
        for (auto& seg : node.pathSegments) {
            if (seg.text.size() >= 3 && seg.text.size() > best.size()) {
                best = seg.text;
            }
        }
        return best;
    }
    if (node.type == QueryNodeType::AND) {
        std::string best;
        for (auto& child : node.children) {
            auto t = bestPathSegTerm(*child);
            if (t.size() > best.size()) best = t;
        }
        return best;
    }
    return {};
}

/// Extract extension filter values from AND-level ext: FILTER nodes in the AST.
/// Returns the collected extList values for the first ext: filter found at AND level.
/// For OR queries or deeply nested ext:, returns empty (can't pre-filter safely).
static std::vector<std::string> extractExtFilterValues(const QueryNode& node) {
    if (node.type == QueryNodeType::FILTER && node.filterName == "ext") {
        return node.extList;
    }
    if (node.type == QueryNodeType::AND) {
        for (auto& child : node.children) {
            if (child->type == QueryNodeType::FILTER && child->filterName == "ext") {
                return child->extList;
            }
        }
    }
    return {};
}

static void sortUnique(std::vector<uint32_t>& values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

static bool appendUntilThreshold(std::vector<uint32_t>& dest,
                                 const std::vector<uint32_t>& src,
                                 size_t threshold) {
    if (src.empty()) return true;
    if (dest.size() + src.size() > threshold) return false;
    dest.insert(dest.end(), src.begin(), src.end());
    return true;
}

static void unionSortedInto(std::vector<uint32_t>& dest,
                            const std::vector<uint32_t>& src) {
    if (src.empty()) return;
    if (dest.empty()) {
        dest = src;
        return;
    }

    std::vector<uint32_t> merged;
    merged.reserve(dest.size() + src.size());
    std::set_union(dest.begin(), dest.end(),
                   src.begin(), src.end(),
                   std::back_inserter(merged));
    dest = std::move(merged);
}

bool betterMatch(const SearchEngine::Match& a, const SearchEngine::Match& b) {
    if (a.score != b.score) return a.score < b.score;
    return a.idx < b.idx;
}

/// Keep at most `limit` best matches. A full buffer is cut with nth_element
/// once it reaches twice the limit, so a wide hit set does not retain every score.
void considerMatch(std::vector<SearchEngine::Match>& buf, SearchEngine::Match match, size_t limit) {
    buf.push_back(match);
    if (limit == 0 || buf.size() < limit * 2) return;
    std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(limit), buf.end(), betterMatch);
    buf.resize(limit);
}

void boundMatches(std::vector<SearchEngine::Match>& buf, size_t limit) {
    if (limit == 0 || buf.size() <= limit) return;
    std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(limit), buf.end(), betterMatch);
    buf.resize(limit);
}

void noteCapturedId(std::vector<uint32_t>& ids, uint32_t idx,
                    std::atomic<size_t>* count, size_t limit, std::atomic<bool>* exceeded) {
    if (!count) return;
    size_t seen = count->fetch_add(1, std::memory_order_relaxed);
    if (seen < limit) ids.push_back(idx);
    else exceeded->store(true, std::memory_order_relaxed);
}

void commitCaptured(QueryCandidateScope* scope,
                    const std::vector<std::vector<uint32_t>>& parts,
                    bool exceeded) {
    if (!scope || !scope->capturedIds) return;
    if (exceeded) {
        scope->captureExceeded = true;
        return;
    }
    size_t total = 0;
    for (const auto& part : parts) total += part.size();
    if (total > scope->captureLimit) {
        scope->captureExceeded = true;
        return;
    }
    auto& out = *scope->capturedIds;
    out.reserve(out.size() + total);
    for (const auto& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
}

} // anonymous namespace

// Expose extractRegexLiterals for unit testing
namespace me_test {
    std::vector<std::string> extractRegexLiterals(const std::string& pattern) {
        return extractRegexLiteralsImpl(pattern);
    }
}

SearchEngine::FilenameMatcher SearchEngine::makeLiteralFilenameMatcher(const std::string& keyword) {
    return [keyword, key = me::literalSearchKey(keyword)](std::string_view name) {
        return me::findCaseInsensitiveLiteral(name, keyword, key).has_value();
    };
}

bool SearchEngine::matchesFilename(uint32_t index, uint64_t expectedGeneration,
                                   const FilenameMatcher& matcher) const {
    std::shared_lock lock(mutex_);
    return compactionGen_.load(std::memory_order_relaxed) == expectedGeneration &&
        index < types_.size() && types_[index] != 0 &&
        matcher(origNamePool_.view(index)) && filenameVisibleUnlocked(index);
}

std::vector<uint32_t> SearchEngine::queryLiteralFilename(const std::string& keyword,
        const std::string& fileFilter, const std::string& pathFilter,
        uint32_t maxResults, uint64_t generation,
        const std::atomic<uint64_t>* cancellation) const {
    if (keyword.empty()) return {};
    auto filter = fileFilter.empty() ? QueryNode::makeAnd({}) : QueryParser::parse(fileFilter);
    if (!filter) return {};
    const auto matcher = makeLiteralFilenameMatcher(keyword);
    const auto needle = me::normalizeNFC(me::toLower(pathFilter));
    auto acceptsFilename = [&](uint32_t index) {
        if (!matcher(origNamePool_.view(index))) return false;
        if (needle.empty()) return true;
        const auto path = makeFullPath(pathPool_.str(pathIndices_[index]), origNamePool_.str(index));
        return me::normalizeNFC(me::toLower(path)).find(needle) != std::string::npos;
    };
    QueryTimingInfo timing;
    return queryAdvancedNode(std::move(filter), maxResults, true, timing, generation, cancellation,
                             nullptr, acceptsFilename, keyword);
}

bool SearchEngine::matchesMetadataFilter(const QueryNode& filter, const FileRecord& record) {
    const std::string name = me::toLower(record.name);
    const std::string path = me::toLower(record.path);
    std::vector<char> pathBuffer;
    const RegexCache emptyRegexCache;
    return evalNode(filter, record.type, record.size, record.modTime,
                    name.data(), static_cast<uint16_t>(name.size()),
                    path.data(), static_cast<uint16_t>(path.size()), nullptr, 0,
                    record.name.data(), static_cast<uint16_t>(record.name.size()),
                    record.path.data(), static_cast<uint16_t>(record.path.size()),
                    pathBuffer, emptyRegexCache);
}

std::vector<uint32_t> SearchEngine::queryAdvanced(const std::string& input,
                                                   uint32_t maxResults,
                                                   bool useTrigram,
                                                   QueryTimingInfo& timing,
                                                   uint64_t myGen,
                                                   const std::atomic<uint64_t>* genPtr,
                                                   QueryCandidateScope* scope,
                                                   const std::function<bool(uint32_t)>& acceptRecord) const {
    auto ast = QueryParser::parse(input);
    if (!ast) return {};
    return queryAdvancedNode(std::move(ast), maxResults, useTrigram, timing, myGen, genPtr,
                             scope, acceptRecord, input);
}

std::vector<uint32_t> SearchEngine::queryAdvancedNode(std::unique_ptr<QueryNode> ast,
        uint32_t maxResults, bool useTrigram, QueryTimingInfo& timing, uint64_t myGen,
        const std::atomic<uint64_t>* genPtr, QueryCandidateScope* scope,
        const std::function<bool(uint32_t)>& acceptRecord, const std::string& input) const {
    std::atomic<uint64_t> dummyGen{myGen};
    if (!genPtr) genPtr = &dummyGen;
    auto queryStart = std::chrono::steady_clock::now();

    // Transform TERM nodes containing '/' into structured path-segment constraints.
    // e.g. TERM("/usr/local/test") → AND(FILTER("__pathseg",[usr,local]), TERM("test"))
    ast = transformSlashTerms(std::move(ast));

    // Transform TERM nodes containing '*' or '?' from SUBSTRING to GLOB mode.
    ast = transformGlobTerms(std::move(ast));

    // Analyze which record fields the query actually needs
    QueryNeeds needs = analyzeQueryNeeds(*ast);

    // Pre-compile all regex patterns before acquiring lock
    RegexCache regexCache;
    {
        std::vector<const QueryNode*> regexNodes;
        collectRegexNodes(*ast, regexNodes);
        for (auto* rn : regexNodes) {
            re2::RE2::Options opts;
            opts.set_case_sensitive(rn->caseSensitive);
            opts.set_log_errors(false);
            auto re = std::make_unique<re2::RE2>(rn->text, opts);
            if (re->ok()) {
                regexCache.emplace(rn, std::move(re));
            }
            // Invalid regex — evalTerm will return false for this node
        }
    }

    auto beforeLock = std::chrono::steady_clock::now();
    std::shared_lock lock(mutex_);
    auto afterLock = std::chrono::steady_clock::now();

    auto bailCancel = [&]() -> std::vector<uint32_t> {
        if (scope) scope->cancelled = true;
        return {};
    };

    if (scope) scope->observedEpoch = mutationEpoch_.load(std::memory_order_relaxed);
    if (types_.empty()) return {};
    size_t totalSize = types_.size();
    auto beforeTrigram = afterLock, afterTrigram = afterLock;

    // --- Trigram pre-filtering: competitive selection among name, regex, and path trigrams ---
    std::string trigramKey;
    auto allTermKeys = std::vector<std::string>{};
    std::vector<uint32_t> candidates;
    bool useTrigramIndex = false;
    bool narrowed = false;
    bool extOk = false;
    if (scope && scope->restrictIds && scope->restrictEpoch == scope->observedEpoch) {
        narrowed = true;
        scope->usedNarrow = true;
        useTrigramIndex = true;
    }
    if (!narrowed) {
    trigramKey = bestTrigramTerm(*ast);
    allTermKeys = allTrigramTerms(*ast);

    // Stage 1: Plain TERM trigram over both filename and path.
    // For multi-word AND queries, intersect candidates of ALL terms for tighter filtering.
    std::vector<uint32_t> nameCands;
    bool nameOk = false;
    bool stage1AllFound = false;
    size_t stage1RawCandCount = 0;
    if (useTrigram && !trigramKey.empty() && trigramKey.size() >= 3 &&
        !nameTrigramIndex_.empty()) {
        beforeTrigram = std::chrono::steady_clock::now();

        const size_t candidateThreshold = totalSize / 10;
        bool anyCovered = false;
        bool stageTooMany = false;
        if (!nameTrigramIndex_.empty()) {
            if (allTermKeys.size() > 1) {
                // A plain term can match either the filename or any directory component.
                // Build that union per term, then intersect the unions for AND semantics.
                bool allCovered = true;
                std::vector<uint32_t> intersected;
                for (size_t ti = 0; ti < allTermKeys.size() && allCovered; ++ti) {
                    bool nameFound = false;
                    auto termCands = intersectPostingLists(
                        nameTrigramIndex_, allTermKeys[ti], nameFound);

                    bool pathFound = false;
                    if (!pathTrigramIndex_.empty()) {
                        auto pathIdxCands = intersectPostingLists(
                            pathTrigramIndex_, allTermKeys[ti], pathFound);
                        std::vector<uint32_t> expanded;
                        for (uint32_t pi : pathIdxCands) {
                            if (pi >= pathIdxToRecords_.size()) continue;
                            const auto& recIds = pathIdxToRecords_[pi];
                            expanded.insert(expanded.end(), recIds.begin(), recIds.end());
                        }
                        sortUnique(expanded);
                        unionSortedInto(termCands, expanded);
                    }

                    bool pinyinFound = false;
                    if (isAsciiAlphaNumericQuery(allTermKeys[ti]) &&
                        !pinyinInitialsTrigramIndex_.empty()) {
                        auto pinyinCands = intersectPostingLists(
                            pinyinInitialsTrigramIndex_, allTermKeys[ti], pinyinFound);
                        unionSortedInto(termCands, pinyinCands);
                    }

                    if ((!nameFound && !pathFound && !pinyinFound) ||
                        termCands.size() > candidateThreshold) {
                        allCovered = false;
                        stageTooMany = true;
                        break;
                    }
                    if (ti == 0) intersected = std::move(termCands);
                    else intersected = me::intersectSortedPostingLists(intersected, termCands);
                }
                if (allCovered) {
                    anyCovered = true;
                    nameCands = std::move(intersected);
                    stageTooMany = nameCands.size() > candidateThreshold;
                }
            } else {
                bool nameAllFound = false;
                auto nameOnlyCands = intersectPostingLists(nameTrigramIndex_, trigramKey, nameAllFound);
                if (nameAllFound) {
                    anyCovered = true;
                    unionSortedInto(nameCands, nameOnlyCands);
                    stageTooMany = nameCands.size() > candidateThreshold;
                }
            }
        }

        if (allTermKeys.size() <= 1 && !stageTooMany &&
            isAsciiAlphaNumericQuery(trigramKey) &&
            !pinyinInitialsTrigramIndex_.empty()) {
            bool pinyinAllFound = false;
            auto pinyinCands = intersectPostingLists(pinyinInitialsTrigramIndex_, trigramKey, pinyinAllFound);
            if (pinyinAllFound) {
                anyCovered = true;
                unionSortedInto(nameCands, pinyinCands);
                stageTooMany = nameCands.size() > candidateThreshold;
            }
        }

        if (allTermKeys.size() <= 1 && !stageTooMany && !pathTrigramIndex_.empty()) {
            bool pathAllFound = false;
            auto pathIdxCands = intersectPostingLists(pathTrigramIndex_, trigramKey, pathAllFound);
            if (pathAllFound) {
                anyCovered = true;
                std::vector<uint32_t> expandedPathCands;
                for (uint32_t pi : pathIdxCands) {
                    if (pi >= pathIdxToRecords_.size()) continue;
                    const auto& recIds = pathIdxToRecords_[pi];
                    if (!appendUntilThreshold(expandedPathCands, recIds, candidateThreshold)) {
                        expandedPathCands.clear();
                        stageTooMany = true;
                        break;
                    }
                }
                if (!stageTooMany && !expandedPathCands.empty()) {
                    sortUnique(expandedPathCands);
                    unionSortedInto(nameCands, expandedPathCands);
                    stageTooMany = nameCands.size() > candidateThreshold;
                }
            }
        }

        stage1AllFound = anyCovered;
        stage1RawCandCount = nameCands.size();
        nameOk = stage1AllFound && !stageTooMany && nameCands.size() <= candidateThreshold;
        if (!nameOk) nameCands.clear();
        afterTrigram = std::chrono::steady_clock::now();
    }

    // Diagnostic: log why trigram Stage 1 was skipped or failed (for 3+ char queries)
    if (trigramKey.size() >= 3 && !nameOk) {
        bool p2 = phase2Pending_.load(std::memory_order_acquire);
        bool idxEmpty = nameTrigramIndex_.empty();
        LOG_INFO("SearchEngine", "DIAG-TRIGRAM key=\"" << trigramKey
            << "\" SKIP reason="
            << (!useTrigram ? "useTrigram=false" :
                idxEmpty ? "indexEmpty" :
                !stage1AllFound ? "allFound=false" :
                stage1RawCandCount > totalSize / 10 ? "tooManyCands" : "unknown")
            << " phase2Pending=" << p2
            << " indexEmpty=" << idxEmpty
            << " indexBuckets=" << nameTrigramIndex_.size()
            << " allFound=" << stage1AllFound
            << " rawCands=" << stage1RawCandCount
            << " threshold=" << totalSize / 10
            << " totalSize=" << totalSize);
    }

    // Stage 1b: CJK bigram index — for queries containing CJK characters
    if (!nameOk && !cjkBigramIndex_.empty()) {
        auto cjkBigrams = extractCJKBigrams(trigramKey.data(), static_cast<uint16_t>(trigramKey.size()));
        if (!cjkBigrams.empty()) {
            // Intersect CJK bigram posting lists
            std::vector<const std::vector<uint32_t>*> postings;
            bool cjkAllFound = true;
            for (uint64_t bg : cjkBigrams) {
                auto it = cjkBigramIndex_.find(bg);
                if (it == cjkBigramIndex_.end()) { cjkAllFound = false; break; }
                postings.push_back(&it->second);
            }
            if (cjkAllFound && !postings.empty()) {
                std::sort(postings.begin(), postings.end(),
                    [](const auto* a, const auto* b) { return a->size() < b->size(); });
                std::vector<uint32_t> cjkCands(postings[0]->begin(), postings[0]->end());
                for (size_t i = 1; i < postings.size() && !cjkCands.empty(); i++) {
                    cjkCands = me::intersectSortedPostingLists(cjkCands, *postings[i]);
                }
                if (!cjkCands.empty() && cjkCands.size() <= totalSize / 4) {
                    // The CJK bigram index covers filenames only. Records whose
                    // name doesn't match but whose PATH contains the term must
                    // not be dropped, so union in path-trigram candidates (as
                    // Stage 1 does for single terms). If the union overflows the
                    // threshold, fall back to the linear scan below.
                    bool pathComplete = true;
                    if (!pathTrigramIndex_.empty()) {
                        bool pathFound = false;
                        auto pathIdxCands = intersectPostingLists(
                            pathTrigramIndex_, trigramKey, pathFound);
                        if (pathFound) {
                            std::vector<uint32_t> expandedPathCands;
                            for (uint32_t pi : pathIdxCands) {
                                if (pi >= pathIdxToRecords_.size()) continue;
                                const auto& recIds = pathIdxToRecords_[pi];
                                if (!appendUntilThreshold(expandedPathCands, recIds,
                                                          totalSize / 4)) {
                                    expandedPathCands.clear();
                                    pathComplete = false;
                                    break;
                                }
                            }
                            if (pathComplete) {
                                sortUnique(expandedPathCands);
                                unionSortedInto(cjkCands, expandedPathCands);
                            }
                        }
                    }
                    if (pathComplete && !cjkCands.empty() &&
                        cjkCands.size() <= totalSize / 4) {
                        nameCands = std::move(cjkCands);
                        nameOk = true;
                    }
                }
            }
        }
    }

    // Stage 2: Regex trigram (only if name failed)
    // Uses UNION (not AND) across atoms because FilteredRE2 atoms may have
    // OR semantics (e.g. alternation `foo|bar` → atoms are OR-related).
    if (useTrigram && !nameOk && !nameTrigramIndex_.empty()) {
        auto regexLiterals = extractRegexLiteralsFromAST(*ast);
        if (!regexLiterals.empty()) {
            beforeTrigram = std::chrono::steady_clock::now();
            nameCands = unionPostingListsMulti(nameTrigramIndex_, regexLiterals);
            nameOk = !nameCands.empty() && nameCands.size() <= totalSize / 10;
            if (!nameOk) nameCands.clear();
            afterTrigram = std::chrono::steady_clock::now();
        }
    }

    // Stage 3: Path trigram — always attempt (compete with name trigram)
    std::vector<uint32_t> pathCands;
    bool pathOk = false;
    if (useTrigram && !pathTrigramIndex_.empty()) {
        std::string pathSegKey = bestPathSegTerm(*ast);
        if (pathSegKey.size() >= 3) {
            bool allFound = false;
            auto pathIdxCands = intersectPostingLists(pathTrigramIndex_, pathSegKey, allFound);
            if (allFound) {
                // Early-exit: if name trigram already succeeded and path index count
                // is >= nameCands (each path index expands to >=1 record), expansion
                // cannot produce fewer candidates — skip the expensive expansion.
                bool skipExpansion = nameOk && pathIdxCands.size() >= nameCands.size();
                if (!skipExpansion) {
                    for (uint32_t pi : pathIdxCands) {
                        if (genPtr->load(std::memory_order_relaxed) != myGen) return bailCancel();
                        if (pi >= pathIdxToRecords_.size()) continue;
                        const auto& recIds = pathIdxToRecords_[pi];
                        pathCands.insert(pathCands.end(), recIds.begin(), recIds.end());
                    }
                    std::sort(pathCands.begin(), pathCands.end());
                    pathCands.erase(std::unique(pathCands.begin(), pathCands.end()), pathCands.end());
                    pathOk = pathCands.size() <= totalSize / 4;
                    if (!pathOk) pathCands.clear();
                }
            }
            afterTrigram = std::chrono::steady_clock::now();
        }
    }

    // Stage 4: Extension index pre-filtering
    std::vector<uint32_t> extCands;
    {
        auto extValues = extractExtFilterValues(*ast);
        if (!extValues.empty() && !extensionIndex_.empty()) {
            // Union posting lists for all requested extensions
            for (const auto& ext : extValues) {
                auto it = extensionIndex_.find(ext);
                if (it != extensionIndex_.end()) {
                    extCands.insert(extCands.end(), it->second.begin(), it->second.end());
                }
            }
            if (extValues.size() > 1) {
                std::sort(extCands.begin(), extCands.end());
                extCands.erase(std::unique(extCands.begin(), extCands.end()), extCands.end());
            }
            extOk = true; // Extension index is precise — empty means no matches
        }
    }

    // Stage 5: Pick best — fewer candidates wins
    // Collect all viable candidate sets and pick the smallest
    struct CandidateSet {
        std::vector<uint32_t>* cands;
        const char* label;
    };
    std::vector<CandidateSet> viable;
    if (nameOk) viable.push_back({&nameCands, "name"});
    if (pathOk) viable.push_back({&pathCands, "path"});
    if (extOk)  viable.push_back({&extCands,  "ext"});

    if (!viable.empty()) {
        // Find smallest
        auto best = &viable[0];
        for (size_t i = 1; i < viable.size(); i++) {
            if (viable[i].cands->size() < best->cands->size()) {
                best = &viable[i];
            }
        }
        candidates = std::move(*best->cands);
        // If the winner is not name trigram, clear trigramKey for label purposes
        if (std::string(best->label) != "name") {
            trigramKey.clear();
        }
        useTrigramIndex = true;
    }
    } // !narrowed

    const uint32_t* scanIds = nullptr;
    size_t scanCount = 0;
    if (narrowed) {
        scanIds = scope->restrictIds->data();
        scanCount = scope->restrictIds->size();
    } else if (useTrigramIndex) {
        scanIds = candidates.data();
        scanCount = candidates.size();
    }
    const bool scanCandidates = narrowed || useTrigramIndex;
    std::atomic<size_t> capturedCount{0};
    std::atomic<bool> capturedExceeded{false};
    const bool captureIds = scope && scope->capturedIds != nullptr;
    const size_t captureLimit = captureIds ? scope->captureLimit : 0;
    std::atomic<size_t>* captureCountPtr = captureIds ? &capturedCount : nullptr;
    std::atomic<bool>* captureExceededPtr = captureIds ? &capturedExceeded : nullptr;

    // Evaluate AST against each candidate (or all records for linear scan)
    // Uses SearchEngine::Match (declared in SearchEngine.h)
    std::vector<Match> merged;
    std::vector<char> pathBuf;

    // Extract scoring terms from AST — hoisted out of per-record loop
    std::vector<std::string> scoringTerms = extractScoringTerms(*ast);

    auto beforePhase = std::chrono::steady_clock::now();

    if (scanCandidates) {
        // Trigram-filtered path with parallel dispatch + software prefetch.
        // A narrowed query scans the previous hit list instead.
        const size_t candidateCount = scanCount;
        constexpr size_t PARALLEL_THRESHOLD = 10000;
        constexpr size_t PREFETCH_DIST = 8;

        if (candidateCount >= PARALLEL_THRESHOLD) {
            // Large candidate set — parallel dispatch_apply with prefetch
            unsigned numThreads = std::thread::hardware_concurrency();
            if (numThreads < 1) numThreads = 1;
            if (numThreads > 32) numThreads = 32;
            size_t chunkSize = (candidateCount + numThreads - 1) / numThreads;

            auto threadResults = std::make_shared<std::vector<std::vector<Match>>>(numThreads);
            auto threadIds = std::make_shared<std::vector<std::vector<uint32_t>>>(numThreads);
            uint64_t capturedGen = myGen;
            const uint32_t* candidatesData = scanIds;
            const auto* astPtr = ast.get();
            const auto* typesPtr = types_.data();
            const auto* sizesPtr = sizes_.data();
            const auto* modTimesPtr = modTimes_.data();
            const auto& namePool = namePool_;
            const auto& pinyinPool = pinyinInitialsPool_;
            const auto& origNamePool = origNamePool_;
            const auto& pathPool = pathPool_;
            const auto& pIndices = pathIndices_;
            // Per-thread RE2 clones to avoid DFA mutex contention
            auto perThreadCaches = cloneRegexCachePerThread(regexCache, numThreads);
            auto* ptcPtr = perThreadCaches.data();
            const auto& sTerms = scoringTerms;

            dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
            auto evaluateChunk = [&](size_t t) {
                size_t start = t * chunkSize;
                size_t end = std::min(start + chunkSize, candidateCount);
                if (start >= end) return;
                auto& local = (*threadResults)[t];
                auto& localIds = (*threadIds)[t];
                std::vector<char> localPathBuf;
                std::string lowerPathBuf;
                const auto& regCache = ptcPtr[t];
                for (size_t ci = start; ci < end; ci++) {
                    if ((ci & 1023) == 0 && genPtr->load(std::memory_order_relaxed) != capturedGen) return;
                    if (ci + PREFETCH_DIST < end) {
                        uint32_t futureIdx = candidatesData[ci + PREFETCH_DIST];
                        __builtin_prefetch(typesPtr + futureIdx, 0, 0);
                        __builtin_prefetch(namePool.entries() + futureIdx, 0, 0);
                    }
                    uint32_t idx = candidatesData[ci];
                    if (typesPtr[idx] == 0 || !filenameVisibleUnlocked(static_cast<uint32_t>(idx))) continue;
                    const char* nd = namePool.data(idx);
                    uint16_t nl = namePool.length(idx);
                    const char* pyd = nullptr;
                    uint16_t pyl = 0;
                    if (idx < pinyinPool.entryCount()) {
                        pyd = pinyinPool.data(idx);
                        pyl = pinyinPool.length(idx);
                    }
                    uint32_t pi = pIndices[idx];
                    const char* opd = pathPool.data(pi);
                    uint16_t opl = pathPool.length(pi);
                    uint16_t lowerOpl = lowerPathInto(opd, opl, lowerPathBuf);
                    const char* ond = origNamePool.data(idx);
                    uint16_t onl = origNamePool.length(idx);
                    if (!evalNode(*astPtr, typesPtr[idx], sizesPtr[idx],
                                  static_cast<time_t>(modTimesPtr[idx]),
                                  nd, nl, lowerPathBuf.data(), lowerOpl, pyd, pyl, ond, onl, opd, opl,
                                  localPathBuf, regCache)) continue;
                    uint32_t sc = computeMultiTermScore(nd, nl, sTerms,
                                                        static_cast<uint32_t>(opl + 1 + nl));
                    if (acceptRecord && !acceptRecord(idx)) continue;
                    noteCapturedId(localIds, idx, captureCountPtr, captureLimit, captureExceededPtr);
                    considerMatch(local, {idx, sc}, maxResults);
                }
                boundMatches(local, maxResults);
            };
            using EvaluateChunk = decltype(evaluateChunk);
            dispatch_apply_f(numThreads, queue, &evaluateChunk, [](void* context, size_t t) {
                (*static_cast<EvaluateChunk*>(context))(t);
            });

            if (genPtr->load(std::memory_order_relaxed) != myGen) return bailCancel();
            commitCaptured(scope, *threadIds, capturedExceeded.load(std::memory_order_relaxed));
            for (auto& v : *threadResults) {
                merged.insert(merged.end(), v.begin(), v.end());
            }
        } else {
            // Small candidate set — single-threaded with prefetch
            std::string smallLowerPathBuf;
            std::vector<uint32_t> serialIds;
            const uint32_t* candidatesData = scanIds;
            const auto* smallTypesPtr = types_.data();
            const auto* smallSizesPtr = sizes_.data();
            const auto* smallModTimesPtr = modTimes_.data();
            for (size_t ci = 0; ci < candidateCount; ci++) {
                if ((ci & 1023) == 0 && genPtr->load(std::memory_order_relaxed) != myGen) return bailCancel();
                if (ci + PREFETCH_DIST < candidateCount) {
                    uint32_t futureIdx = candidatesData[ci + PREFETCH_DIST];
                    __builtin_prefetch(smallTypesPtr + futureIdx, 0, 0);
                    __builtin_prefetch(namePool_.entries() + futureIdx, 0, 0);
                }
                uint32_t idx = candidatesData[ci];
                if (smallTypesPtr[idx] == 0 || !filenameVisibleUnlocked(idx)) continue;
                const char* nd = namePool_.data(idx);
                uint16_t nl = namePool_.length(idx);
                const char* pyd = nullptr;
                uint16_t pyl = 0;
                if (idx < pinyinInitialsPool_.entryCount()) {
                    pyd = pinyinInitialsPool_.data(idx);
                    pyl = pinyinInitialsPool_.length(idx);
                }
                uint32_t pi = pathIndices_[idx];
                const char* opd = pathPool_.data(pi);
                uint16_t opl = pathPool_.length(pi);
                uint16_t lowerOpl = lowerPathInto(opd, opl, smallLowerPathBuf);
                const char* ond = origNamePool_.data(idx);
                uint16_t onl = origNamePool_.length(idx);
                if (!evalNode(*ast, smallTypesPtr[idx], smallSizesPtr[idx],
                              static_cast<time_t>(smallModTimesPtr[idx]),
                              nd, nl, smallLowerPathBuf.data(), lowerOpl, pyd, pyl, ond, onl, opd, opl,
                              pathBuf, regexCache)) continue;
                uint32_t sc = computeMultiTermScore(nd, nl, scoringTerms,
                                                    static_cast<uint32_t>(opl + 1 + nl));
                if (acceptRecord && !acceptRecord(idx)) continue;
                noteCapturedId(serialIds, idx, captureCountPtr, captureLimit, captureExceededPtr);
                considerMatch(merged, {idx, sc}, maxResults);
            }
            boundMatches(merged, maxResults);
            commitCaptured(scope, {serialIds}, capturedExceeded.load(std::memory_order_relaxed));
        }
    } else {
        // Linear scan — parallelize with GCD dispatch_apply
        unsigned numThreads = std::thread::hardware_concurrency();
        if (numThreads < 1) numThreads = 1;
        if (numThreads > 32) numThreads = 32;
        // For small record sets, don't over-parallelize
        if (totalSize < 10000) numThreads = 1;

        size_t chunkSize = (totalSize + numThreads - 1) / numThreads;
        auto threadResults = std::make_shared<std::vector<std::vector<Match>>>(numThreads);
        auto threadIds = std::make_shared<std::vector<std::vector<uint32_t>>>(numThreads);

        uint64_t capturedGen = myGen;
        bool pureFilter = needs.isPureFilter();

        // Capture references for block
        const auto* astPtr = ast.get();
        const auto* typesPtr = types_.data();
        const auto* sizesPtr = sizes_.data();
        const auto* modTimesPtr = modTimes_.data();
        const auto& namePool = namePool_;
        const auto& pinyinPool = pinyinInitialsPool_;
        const auto& origNamePool = origNamePool_;
        const auto& pathPool = pathPool_;
        const auto& pIndices = pathIndices_;
        // Per-thread RE2 clones to avoid DFA mutex contention
        auto perThreadCaches = cloneRegexCachePerThread(regexCache, numThreads);
        auto* ptcPtr = perThreadCaches.data();
        const auto& sTerms = scoringTerms;

        dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        auto evaluateChunk = [&](size_t t) {
            size_t start = t * chunkSize;
            size_t end = std::min(start + chunkSize, totalSize);
            if (start >= end) return;

            auto& local = (*threadResults)[t];
            auto& localIds = (*threadIds)[t];
            std::vector<char> localPathBuf;
            std::string lowerPathBuf;
            const auto& regCache = ptcPtr[t];

            if (pureFilter) {
                // ── SIMD-batched pure-filter fast path ──
                size_t idx = start;

                size_t alignedStart = (start + 15) & ~size_t(15);
                if (alignedStart > end) alignedStart = end;

                // Scalar pre-amble
                for (; idx < alignedStart; idx++) {
                    if (typesPtr[idx] == 0 || !filenameVisibleUnlocked(static_cast<uint32_t>(idx))) continue;
                    if (!evalNode(*astPtr, typesPtr[idx], sizesPtr[idx],
                                  static_cast<time_t>(modTimesPtr[idx]),
                                  nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                  localPathBuf, regCache)) continue;
                    if (acceptRecord && !acceptRecord(static_cast<uint32_t>(idx))) continue;
                    uint32_t id = static_cast<uint32_t>(idx);
                    noteCapturedId(localIds, id, captureCountPtr, captureLimit, captureExceededPtr);
                    considerMatch(local, {id, SearchEngine::encodeScore(0, 0, 0)}, maxResults);
                }

                // SIMD main loop: 16 records per iteration
                for (; idx + 16 <= end; idx += 16) {
                    if ((idx & 4095) == 0 && genPtr->load(std::memory_order_relaxed) != capturedGen) return;

                    uint16_t liveMask = me::simdTypeLive16(typesPtr + idx);
                    if (liveMask == 0) continue;

                    while (liveMask) {
                        int bit = __builtin_ctz(liveMask);
                        size_t ri = idx + bit;
                        if (!filenameVisibleUnlocked(static_cast<uint32_t>(ri))) { liveMask &= liveMask - 1; continue; }
                        if (evalNode(*astPtr, typesPtr[ri], sizesPtr[ri],
                                     static_cast<time_t>(modTimesPtr[ri]),
                                     nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                     localPathBuf, regCache) &&
                            (!acceptRecord || acceptRecord(static_cast<uint32_t>(ri)))) {
                            uint32_t id = static_cast<uint32_t>(ri);
                            noteCapturedId(localIds, id, captureCountPtr, captureLimit, captureExceededPtr);
                            considerMatch(local, {id, SearchEngine::encodeScore(0, 0, 0)}, maxResults);
                        }
                        liveMask &= liveMask - 1;
                    }
                }

                // Scalar tail
                for (; idx < end; idx++) {
                    if (typesPtr[idx] == 0 || !filenameVisibleUnlocked(static_cast<uint32_t>(idx))) continue;
                    if (!evalNode(*astPtr, typesPtr[idx], sizesPtr[idx],
                                  static_cast<time_t>(modTimesPtr[idx]),
                                  nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                  localPathBuf, regCache)) continue;
                    if (acceptRecord && !acceptRecord(static_cast<uint32_t>(idx))) continue;
                    uint32_t id = static_cast<uint32_t>(idx);
                    noteCapturedId(localIds, id, captureCountPtr, captureLimit, captureExceededPtr);
                    considerMatch(local, {id, SearchEngine::encodeScore(0, 0, 0)}, maxResults);
                }
            } else {
                // ── Full evaluation path (needs string access) ──
                for (size_t idx = start; idx < end; idx++) {
                    if ((idx & 4095) == 0 && genPtr->load(std::memory_order_relaxed) != capturedGen) return;

                    if (typesPtr[idx] == 0 || !filenameVisibleUnlocked(static_cast<uint32_t>(idx))) continue;
                    const char* nd = namePool.data(static_cast<uint32_t>(idx));
                    uint16_t nl = namePool.length(static_cast<uint32_t>(idx));
                    const char* pyd = nullptr;
                    uint16_t pyl = 0;
                    if (idx < pinyinPool.entryCount()) {
                        pyd = pinyinPool.data(static_cast<uint32_t>(idx));
                        pyl = pinyinPool.length(static_cast<uint32_t>(idx));
                    }
                    uint32_t pi = pIndices[idx];
                    const char* opd = pathPool.data(pi);
                    uint16_t opl = pathPool.length(pi);
                    uint16_t lowerOpl = lowerPathInto(opd, opl, lowerPathBuf);
                    const char* ond = origNamePool.data(static_cast<uint32_t>(idx));
                    uint16_t onl = origNamePool.length(static_cast<uint32_t>(idx));

                    if (!evalNode(*astPtr, typesPtr[idx], sizesPtr[idx],
                                  static_cast<time_t>(modTimesPtr[idx]),
                                  nd, nl, lowerPathBuf.data(), lowerOpl, pyd, pyl, ond, onl, opd, opl,
                                  localPathBuf, regCache)) continue;

                    uint32_t sc = computeMultiTermScore(nd, nl, sTerms,
                                                        static_cast<uint32_t>(opl + 1 + nl));
                    uint32_t id = static_cast<uint32_t>(idx);
                    if (acceptRecord && !acceptRecord(id)) continue;
                    noteCapturedId(localIds, id, captureCountPtr, captureLimit, captureExceededPtr);
                    considerMatch(local, {id, sc}, maxResults);
                }
            }
            boundMatches(local, maxResults);
        };
        using EvaluateChunk = decltype(evaluateChunk);
        dispatch_apply_f(numThreads, queue, &evaluateChunk, [](void* context, size_t t) {
            (*static_cast<EvaluateChunk*>(context))(t);
        });

        // Check if superseded after dispatch_apply
        if (genPtr->load(std::memory_order_relaxed) != myGen) return bailCancel();
        commitCaptured(scope, *threadIds, capturedExceeded.load(std::memory_order_relaxed));

        // Merge thread-local results
        for (auto& v : *threadResults) {
            merged.insert(merged.end(), v.begin(), v.end());
        }
    }

    auto afterPhase = std::chrono::steady_clock::now();

    // Release lock before sorting
    auto beforeUnlock = std::chrono::steady_clock::now();
    lock.unlock();

    // Sort by composite score (lower = better), then record index.
    auto beforeSort = std::chrono::steady_clock::now();
    auto cmp = [](const Match& a, const Match& b) {
        return betterMatch(a, b);
    };

    size_t resultCount = merged.size();
    if (maxResults > 0 && resultCount > maxResults) resultCount = maxResults;

    if (resultCount < merged.size()) {
        std::partial_sort(merged.begin(), merged.begin() + resultCount, merged.end(), cmp);
    } else {
        std::sort(merged.begin(), merged.end(), cmp);
    }
    auto afterSort = std::chrono::steady_clock::now();

    std::vector<uint32_t> result;
    result.reserve(resultCount);
    for (size_t i = 0; i < resultCount; i++) {
        result.push_back(merged[i].idx);
    }

    // Populate timing
    auto toMs = [](auto dur) { return std::chrono::duration<double, std::milli>(dur).count(); };
    timing.totalMs = toMs(std::chrono::steady_clock::now() - queryStart);
    timing.lockWaitMs = toMs(afterLock - beforeLock);
    timing.lockHeldMs = toMs(beforeUnlock - afterLock);
    timing.sortMs = toMs(afterSort - beforeSort);
    timing.trigramMs = toMs(afterTrigram - beforeTrigram);
    timing.phase1Ms = 0;
    timing.phase2Ms = toMs(afterPhase - beforePhase);
    timing.totalRecords = totalSize;
    timing.candidates = narrowed ? scanCount : candidates.size();
    timing.nameMatches = 0;
    timing.pathMatches = 0;
    timing.resultCount = result.size();
    timing.usedTrigram = useTrigramIndex && !narrowed;
    if (narrowed) {
        timing.searchPath = "advanced-narrow";
    } else if (useTrigramIndex) {
        if (!trigramKey.empty()) {
            timing.searchPath = "advanced-trigram";
        } else if (extOk && !extractExtFilterValues(*ast).empty()) {
            timing.searchPath = "advanced-ext-index";
        } else if (!bestPathSegTerm(*ast).empty()) {
            timing.searchPath = "advanced-path-trigram";
        } else {
            timing.searchPath = "advanced-regex-trigram";
        }
    } else if (needs.isPureFilter()) {
        timing.searchPath = "advanced-pure-filter-soa-gcd";
    } else {
        timing.searchPath = "advanced-linear-gcd";
    }

    auto ms = static_cast<long long>(timing.totalMs);
    if (ms > 100) {
        LOG_INFO("SearchEngine", "QueryAdvanced \"" << input << "\" total=" << ms
            << "ms | path=" << timing.searchPath
            << " candidates=" << timing.candidates
            << " results=" << timing.resultCount
            << " totalRecords=" << timing.totalRecords);
    }

    return result;
}

bool SearchEngine::NarrowKey::narrowsFrom(const NarrowKey& previous) const {
    if (pinyin != previous.pinyin) return false;
    if (previous.terms.empty() || terms.size() < previous.terms.size()) return false;
    for (size_t i = 0; i < previous.terms.size(); ++i) {
        if (terms[i].caseSensitive != previous.terms[i].caseSensitive) return false;
        const std::string& older = previous.terms[i].text;
        const std::string& newer = terms[i].text;
        if (newer.size() < older.size() || newer.find(older) == std::string::npos) return false;
    }
    return true;
}

bool SearchEngine::plainSubstringKey(const std::string& input, NarrowKey& out) const {
    auto ast = QueryParser::parse(input);
    if (!ast) return false;
    ast = transformSlashTerms(std::move(ast));
    ast = transformGlobTerms(std::move(ast));
    if (!ast) return false;

    std::function<bool(const QueryNode&, std::vector<NarrowTerm>&)> collect =
        [&](const QueryNode& node, std::vector<NarrowTerm>& terms) -> bool {
            if (node.type == QueryNodeType::TERM) {
                if (node.mode != MatchMode::SUBSTRING) return false;
                if (node.matchPath || node.nameOnly || node.useNameKind || node.text.empty()) return false;
                NarrowTerm term;
                term.caseSensitive = node.caseSensitive;
                term.text = node.caseSensitive ? node.text : node.textLower;
                terms.push_back(std::move(term));
                return true;
            }
            if (node.type != QueryNodeType::AND || node.children.empty()) return false;
            for (const auto& child : node.children) {
                if (!child || !collect(*child, terms)) return false;
            }
            return !terms.empty();
        };

    NarrowKey key;
    key.pinyin = options_.enablePinyinInitials;
    if (!collect(*ast, key.terms)) return false;
    out = std::move(key);
    return true;
}

bool SearchEngine::loadNarrowIds(const NarrowKey& key, std::vector<uint32_t>& ids, uint64_t& epoch) const {
    std::lock_guard<std::mutex> lock(narrowMutex_);
    if (!narrowValid_) return false;
    if (mutationEpoch_.load(std::memory_order_acquire) != narrowEpoch_) return false;
    if (!key.narrowsFrom(narrowKey_)) return false;
    ids = narrowIds_;
    epoch = narrowEpoch_;
    return true;
}

void SearchEngine::storeNarrowIds(const NarrowKey& key, std::vector<uint32_t> ids, uint64_t epoch) const {
    if (ids.size() > kNarrowCaptureLimit) return;
    std::lock_guard<std::mutex> lock(narrowMutex_);
    if (mutationEpoch_.load(std::memory_order_acquire) != epoch) return;
    narrowKey_ = key;
    narrowIds_ = std::move(ids);
    narrowEpoch_ = epoch;
    narrowValid_ = true;
}
