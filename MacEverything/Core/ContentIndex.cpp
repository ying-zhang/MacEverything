#include "ContentIndex.h"
#include "PathUtils.h"
#include "Logger.h"
#include "StringUtils.h"
#include "SIMDSearch.h"
#include "PostingListIntersection.h"
#include "TrigramExtraction.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <cctype>
#include <cstring>
#include <atomic>
#include <chrono>
#include <thread>
#include <string_view>
#include <sys/sysctl.h>
#include <unistd.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/stat.h>

// --- Magic and version for binary persistence ---
static constexpr char CONTENT_MAGIC[4] = {'M', 'E', 'C', 'I'};
static constexpr uint32_t CONTENT_FORMAT_VERSION = 5;
static constexpr uint32_t LEGACY_CONTENT_FORMAT_VERSION = 4;
static constexpr uint64_t kMinContentIndexLoadMemory = 512ULL * 1024 * 1024;
static constexpr uint64_t kMaxContentIndexLoadMemory = 2ULL * 1024 * 1024 * 1024;
static constexpr uint64_t kEstimatedFileInfoBytes = 256;
// Account for the trigram in both the file entry and the posting-list hash
// table, including vector/hash-node overhead.
static constexpr uint64_t kEstimatedBytesPerTrigram = 32;

static uint64_t contentIndexLoadMemoryBudget() {
    uint64_t physicalMemory = 0;
    size_t size = sizeof(physicalMemory);
    if (sysctlbyname("hw.memsize", &physicalMemory, &size, nullptr, 0) != 0 ||
        physicalMemory == 0) {
        return kMinContentIndexLoadMemory;
    }

    // Keep most memory available for the app, filesystem cache, and the name
    // index while loading the content index.
    const uint64_t adaptiveBudget = physicalMemory / 3;
    return std::clamp(adaptiveBudget, kMinContentIndexLoadMemory,
                      kMaxContentIndexLoadMemory);
}

// A file shorter than three folded bytes has no trigram. Store its entire
// key with the byte count in the high byte so short queries can still find it.
static Trigram shortContentKey(std::string_view text) {
    Trigram key = static_cast<Trigram>(text.size()) << 24;
    key |= static_cast<uint8_t>(text[0]);
    if (text.size() == 2) key |= static_cast<Trigram>(static_cast<uint8_t>(text[1])) << 8;
    return key;
}

static bool postingMatchesShortKey(Trigram posting, std::string_view key) {
    if (posting >> 24) {
        if (key.size() == 2) return posting == shortContentKey(key);
        const auto byte = static_cast<uint8_t>(key[0]);
        return (posting & 0xff) == byte ||
            (posting >> 24 == 2 && ((posting >> 8) & 0xff) == byte);
    }
    const auto a = static_cast<uint8_t>(key[0]);
    if (key.size() == 1) {
        return (posting >> 16) == a || ((posting >> 8) & 0xff) == a || (posting & 0xff) == a;
    }
    const auto pair = (static_cast<uint32_t>(a) << 8) | static_cast<uint8_t>(key[1]);
    return (posting >> 8) == pair || (posting & 0xffff) == pair;
}

static bool isUTF8Continuation(unsigned char byte) {
    return (byte & 0xc0) == 0x80;
}

// Exclude a partial final code point before passing the window to Core Foundation.
static size_t completeUTF8Prefix(std::string_view text) {
    if (text.empty()) return 0;
    size_t lead = text.size() - 1;
    while (lead > 0 && isUTF8Continuation(text[lead])) --lead;
    unsigned char byte = text[lead];
    size_t width = 1;
    if (byte >= 0xc2 && byte <= 0xdf) width = 2;
    else if (byte >= 0xe0 && byte <= 0xef) width = 3;
    else if (byte >= 0xf0 && byte <= 0xf4) width = 4;
    return text.size() - lead < width ? lead : text.size();
}

const std::vector<std::string>& ContentIndex::defaultExtensions() {
    static const std::vector<std::string> extensions = {
        "txt", "md", "markdown", "rst", "csv", "tsv", "log", "tex",
        "json", "jsonl", "yaml", "yml", "toml", "ini", "cfg", "conf", "xml",
        "html", "htm", "css", "scss", "sql", "sh", "bash", "zsh", "fish",
        "py", "rb", "js", "ts", "jsx", "tsx", "swift", "c", "h", "cpp", "hpp",
        "cc", "m", "mm", "rs", "go", "java", "kt", "php", "lua",
        "makefile", "dockerfile", "readme", "license"
    };
    return extensions;
}

ContentIndex::ContentIndex() {
    for (const auto& ext : defaultExtensions()) extensions_.insert(ext);
}

// --- Configuration ---

void ContentIndex::setExtensions(const std::vector<std::string>& exts) {
    std::unique_lock lock(mutex_);
    extensions_.clear();
    for (const auto& ext : exts) {
        auto normalized = me::toLower(ext);
        if (!normalized.empty() && normalized != noFileTypesToken) {
            extensions_.insert(std::move(normalized));
        }
    }
}

void ContentIndex::setMaxFileSize(uint64_t bytes) {
    std::unique_lock lock(mutex_);
    maxFileSize_ = bytes;
}

std::vector<std::string> ContentIndex::getExtensions() const {
    std::shared_lock lock(mutex_);
    return std::vector<std::string>(extensions_.begin(), extensions_.end());
}

uint64_t ContentIndex::getMaxFileSize() const {
    std::shared_lock lock(mutex_);
    return maxFileSize_;
}

// --- Helpers ---

uint64_t ContentIndex::hashContent(const std::string& content) {
    // FNV-1a hash
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : content) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool ContentIndex::hasAllowedExtension(const std::string& filename) const {
    std::shared_lock lock(mutex_);
    return hasAllowedExtensionLocked(filename);
}

bool ContentIndex::hasAllowedExtensionLocked(const std::string& filename) const {
    const std::string lowerName = me::toLower(filename);
    // Exact filenames such as Makefile and Dockerfile are supported as well.
    if (extensions_.count(lowerName) > 0) return true;
    size_t dotPos = filename.rfind('.');
    if (dotPos == 0 && extensions_.count(me::toLower(filename.substr(1))) > 0) return true;
    if (dotPos == std::string::npos || dotPos == 0 || dotPos == filename.size() - 1) {
        return extensions_.count(extensionlessToken) > 0;
    }

    std::string ext = me::toLower(filename.substr(dotPos + 1));
    return extensions_.count(ext) > 0;
}

std::optional<std::string> ContentIndex::readFileIfText(
    const std::string& path, uint64_t maxSize, timespec& changeTime) const {
    // Avoid following a replaced symlink or blocking in open on a FIFO.
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return std::nullopt;
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        close(fd);
        return std::nullopt;
    }
    const auto fileSize = static_cast<uint64_t>(st.st_size);
    if (!S_ISREG(st.st_mode) || fileSize == 0 || fileSize > maxSize) {
        close(fd);
        return std::string{};
    }
    FILE* f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        return std::nullopt;
    }

    std::string content(static_cast<size_t>(fileSize), '\0');
    const auto testReader = fileReaderForTests_.load();
    const size_t bytesRead = testReader ? testReader(content.data(), content.size(), f)
                                        : fread(content.data(), 1, content.size(), f);
    struct stat after{};
    const bool complete = bytesRead == content.size() && !ferror(f) &&
        fstat(fd, &after) == 0 && after.st_size == st.st_size &&
        (st.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec && st.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec) &&
        (st.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec && st.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec);
    fclose(f);
    if (!complete) return std::nullopt;

    // Check for binary (NUL byte in first 8KB)
    size_t checkLen = std::min(bytesRead, size_t(8192));
    for (size_t i = 0; i < checkLen; i++) {
        if (content[i] == '\0') return std::string{};
    }

    changeTime = st.st_ctimespec;
    return content;
}

// --- Trigram extraction ---

std::vector<Trigram> ContentIndex::extractTrigrams(const std::string& text) {
    return me::extractByteTrigrams(text);
}

// --- Snippet generation ---

std::string ContentIndex::generateSnippet(const std::string& path,
                                           const std::string& keyword,
                                           uint32_t& outOffset,
                                           uint32_t contextChars,
                                           uint64_t maxReadBytes,
                                           bool requireWholeFileWithinLimit,
                                           const std::function<bool()>& shouldCancel) {
    outOffset = 0;
    if (keyword.empty() || (shouldCancel && shouldCancel())) return {};

    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return {};
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return {};
    }
    FILE* f = fdopen(fd, "rb");
    if (!f) { close(fd); return {}; }

    uint64_t fileSize = static_cast<uint64_t>(st.st_size);
    if (fileSize == 0 || (requireWholeFileWithinLimit && fileSize > maxReadBytes)) {
        fclose(f);
        return {};
    }

    static constexpr size_t kChunkSize = 64 * 1024;
    const size_t maxRead = std::min(fileSize, maxReadBytes);
    const auto searchKey = me::literalSearchKey(keyword);
    // Keep room for canonical decompositions and case-fold equivalents that
    // occupy more UTF-8 bytes in the file than in the search term.
    const size_t matchWindow = 4 * std::max(keyword.size(),
        me::normalizeNFD(searchKey).size());
    const size_t overlapSize = matchWindow - 1;
    const size_t windowSize = std::min(kChunkSize + std::min(overlapSize, maxRead), maxRead);
    std::string chunk;
    size_t fileOffset = 0;    // absolute position in file of current chunk start
    size_t globalMatchPos = std::string::npos;
    size_t matchLength = keyword.size();
    // Content around the match for snippet extraction
    std::string matchContent;
    size_t matchContentOffset = 0; // file offset where matchContent starts

    while (fileOffset < maxRead) {
        if (shouldCancel && shouldCancel()) { fclose(f); return {}; }
        size_t toRead = std::min(windowSize, maxRead - fileOffset);
        chunk.resize(toRead);
        size_t bytesRead = fread(chunk.data(), 1, toRead, f);
        if (bytesRead == 0) break;
        chunk.resize(bytesRead);
        chunk.resize(completeUTF8Prefix(chunk));

        if (const auto match = me::findCaseInsensitiveLiteral(chunk, keyword, searchKey)) {
            const auto [pos, length] = *match;
            matchLength = length;
            globalMatchPos = fileOffset + pos;
            matchContent = std::move(chunk);
            matchContentOffset = fileOffset;
            break;
        }

        if (bytesRead < toRead || fileOffset + bytesRead >= maxRead) break;
        // Keep sufficient overlap for a boundary-spanning match and start
        // the next window at the beginning of a code point.
        size_t advance = chunk.size() > overlapSize ? chunk.size() - overlapSize : 0;
        while (advance > 0 && advance < chunk.size() &&
               isUTF8Continuation(chunk[advance])) --advance;
        if (advance == 0) advance = bytesRead;
        fileOffset += advance;
        if (fseek(f, static_cast<long>(fileOffset), SEEK_SET) != 0) break;
    }

    fclose(f);

    if (globalMatchPos == std::string::npos) return {};

    outOffset = static_cast<uint32_t>(globalMatchPos);

    // Extract context around the match (positions relative to matchContent)
    size_t localPos = globalMatchPos - matchContentOffset;
    size_t start = (localPos > contextChars) ? localPos - contextChars : 0;
    size_t end = std::min(localPos + matchLength + contextChars, matchContent.size());
    while (start > 0 && isUTF8Continuation(matchContent[start])) --start;
    while (end < matchContent.size() && isUTF8Continuation(matchContent[end])) ++end;

    // Adjust start to a line boundary or word boundary if possible
    if (start > 0) {
        size_t newlinePos = matchContent.rfind('\n', localPos);
        if (newlinePos != std::string::npos && newlinePos >= start) {
            start = newlinePos + 1;
        }
    }

    std::string snippet = matchContent.substr(start, end - start);

    // Replace newlines with spaces for single-line display
    for (char& ch : snippet) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }

    // Trim leading/trailing whitespace
    size_t firstNonSpace = snippet.find_first_not_of(" \t");
    if (firstNonSpace != std::string::npos) {
        snippet = snippet.substr(firstNonSpace);
    }
    size_t lastNonSpace = snippet.find_last_not_of(" \t");
    if (lastNonSpace != std::string::npos) {
        snippet = snippet.substr(0, lastNonSpace + 1);
    }

    // Add ellipsis indicators
    std::string result;
    size_t globalStart = matchContentOffset + start;
    if (globalStart > 0) result += "...";
    result += snippet;
    size_t globalEnd = matchContentOffset + end;
    if (globalEnd < static_cast<size_t>(fileSize)) result += "...";

    return result;
}

// --- Indexing ---

ContentIndexUpdate ContentIndex::indexFile(uint32_t fileIndex, const std::string& fullPath,
                                           time_t modTime, const timespec* observedChangeTime,
                                           bool forceRead) {
    const uint64_t startGeneration = mappingGeneration_.load(std::memory_order_acquire);
    if ((startGeneration & 1U) != 0) return ContentIndexUpdate::Unchanged;

    // Check extension (read lock for config)
    bool allowedExtension = false;
    {
        std::shared_lock lock(mutex_);
        // Extract filename from path
        size_t lastSlash = fullPath.rfind('/');
        std::string filename = (lastSlash != std::string::npos) ? fullPath.substr(lastSlash + 1) : fullPath;
        allowedExtension = !extensions_.empty() && hasAllowedExtensionLocked(filename);
    }
    if (!allowedExtension) {
        std::unique_lock lock(mutex_);
        if (mappingGeneration_.load(std::memory_order_acquire) != startGeneration) {
            return ContentIndexUpdate::Unchanged;
        }
        if (fileInfos_.find(fileIndex) == fileInfos_.end()) return ContentIndexUpdate::Unchanged;
        removeFileInternal(fileIndex);
        return ContentIndexUpdate::Removed;
    }

    // Early exit: if modTime unchanged, skip expensive I/O
    if (!forceRead && modTime > 0) {
        std::shared_lock lock(mutex_);
        auto it = fileInfos_.find(fileIndex);
        if (it != fileInfos_.end() && !it->second.needsRead && it->second.lastModTime == modTime &&
            (!observedChangeTime ||
             (observedChangeTime->tv_sec == 0 && observedChangeTime->tv_nsec == 0) ||
             (it->second.lastChangeTime.tv_sec == observedChangeTime->tv_sec &&
              it->second.lastChangeTime.tv_nsec == observedChangeTime->tv_nsec))) {
            return ContentIndexUpdate::Unchanged;
        }
    }

    // Single I/O: read content and check for binary in one pass
    uint64_t maxSize;
    {
        std::shared_lock lock(mutex_);
        maxSize = maxFileSize_;
    }

    // Single-pass read: open file once, read content, check for binary
    timespec changeTime{};
    auto read = readFileIfText(fullPath, maxSize, changeTime);
    if (!read || read->empty()) {
        std::unique_lock lock(mutex_);
        if (mappingGeneration_.load(std::memory_order_acquire) != startGeneration) {
            return ContentIndexUpdate::Unchanged;
        }
        const auto it = fileInfos_.find(fileIndex);
        if (it == fileInfos_.end()) return ContentIndexUpdate::Unchanged;
        if (!read) {
            if (it->second.needsRead) return ContentIndexUpdate::Unchanged;
            it->second.needsRead = true;
            return ContentIndexUpdate::Upserted;
        }
        removeFileInternal(fileIndex);
        return ContentIndexUpdate::Removed;
    }

    const auto& content = *read;
    uint64_t hash = hashContent(content);
    const auto searchKey = me::literalSearchKey(content);
    auto trigrams = extractTrigrams(searchKey);
    if (!searchKey.empty() && searchKey.size() < 3) trigrams.push_back(shortContentKey(searchKey));

    std::unique_lock lock(mutex_);
    if (mappingGeneration_.load(std::memory_order_acquire) != startGeneration) {
        return ContentIndexUpdate::Unchanged;
    }

    // Remove old entry if exists
    auto oldIt = fileInfos_.find(fileIndex);
    if (oldIt != fileInfos_.end()) {
        auto& previous = oldIt->second;
        if (previous.contentHash == hash) {
            const bool recovered = previous.needsRead;
            previous.needsRead = false;
            const bool changeTimeChanged = previous.lastChangeTime.tv_sec != changeTime.tv_sec ||
                previous.lastChangeTime.tv_nsec != changeTime.tv_nsec;
            previous.lastChangeTime = changeTime;
            if (recovered || changeTimeChanged || (modTime > 0 && previous.lastModTime != modTime) ||
                previous.fullPath != fullPath) {
                previous.lastModTime = modTime;
                previous.fullPath = fullPath;
                return ContentIndexUpdate::Upserted;
            }
            return ContentIndexUpdate::Unchanged;
        }
        // Remove from inverted index
        for (Trigram tri : oldIt->second.trigrams) {
            auto& postingList = invertedIndex_[tri];
            postingList.erase(
                std::remove(postingList.begin(), postingList.end(), fileIndex),
                postingList.end()
            );
            if (postingList.empty()) {
                invertedIndex_.erase(tri);
            }
        }
    }

    // Add to inverted index (sorted insertion for O(n+m) set_intersection)
    for (Trigram tri : trigrams) {
        auto& list = invertedIndex_[tri];
        auto pos = std::lower_bound(list.begin(), list.end(), fileIndex);
        if (pos == list.end() || *pos != fileIndex) {
            list.insert(pos, fileIndex);
        }
    }

    // Store file info
    ContentFileInfo info;
    info.fullPath = fullPath;
    info.contentHash = hash;
    info.trigrams = std::move(trigrams);
    info.lastModTime = modTime;
    info.lastChangeTime = changeTime;
    fileInfos_[fileIndex] = std::move(info);

    return ContentIndexUpdate::Upserted;
}

void ContentIndex::removeFile(uint32_t fileIndex) {
    std::unique_lock lock(mutex_);
    removeFileInternal(fileIndex);
}

void ContentIndex::removeFileInternal(uint32_t fileIndex) {
    auto it = fileInfos_.find(fileIndex);
    if (it == fileInfos_.end()) return;

    // Remove from inverted index
    for (Trigram tri : it->second.trigrams) {
        auto invIt = invertedIndex_.find(tri);
        if (invIt != invertedIndex_.end()) {
            auto& postingList = invIt->second;
            postingList.erase(
                std::remove(postingList.begin(), postingList.end(), fileIndex),
                postingList.end()
            );
            if (postingList.empty()) {
                invertedIndex_.erase(invIt);
            }
        }
    }

    fileInfos_.erase(it);
}

void ContentIndex::remapFileIndices(const std::unordered_map<uint32_t, uint32_t>& remap) {
    std::unique_lock lock(mutex_);

    // Rebuild fileInfos_ with new indices
    std::unordered_map<uint32_t, ContentFileInfo> newFileInfos;
    for (auto& [oldIdx, info] : fileInfos_) {
        auto it = remap.find(oldIdx);
        if (it != remap.end()) {
            newFileInfos[it->second] = std::move(info);
        }
        // If not in remap, the record was tombstoned — drop it
    }
    fileInfos_ = std::move(newFileInfos);

    // Rebuild inverted index from scratch
    invertedIndex_.clear();
    for (auto& [fileIdx, info] : fileInfos_) {
        for (Trigram tri : info.trigrams) {
            auto& list = invertedIndex_[tri];
            auto pos = std::lower_bound(list.begin(), list.end(), fileIdx);
            if (pos == list.end() || *pos != fileIdx) {
                list.insert(pos, fileIdx);
            }
        }
    }
}

void ContentIndex::beginFileIndexRemap() {
    remapMutex_.lock();
    markFileIndexRemapStarted();
}

bool ContentIndex::tryBeginFileIndexRemap() {
    if (!remapMutex_.try_lock()) return false;
    markFileIndexRemapStarted();
    return true;
}

void ContentIndex::endFileIndexRemap() {
    markFileIndexRemapFinished();
    remapMutex_.unlock();
}

void ContentIndex::markFileIndexRemapStarted() {
    mappingGeneration_.fetch_add(1, std::memory_order_acq_rel);
}

void ContentIndex::markFileIndexRemapFinished() {
    mappingGeneration_.fetch_add(1, std::memory_order_release);
}

std::optional<uint64_t> ContentIndex::waitForStableMapping(
    const std::function<bool()>& shouldCancel) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(100);
    const uint64_t generation = mappingGeneration();
    if ((generation & 1U) == 0) return generation;

    // Release the lease before verifying files so slow reads cannot block
    // index mutations. The caller checks the returned generation afterward.
    std::shared_lock lock(remapMutex_, std::defer_lock);
    do {
        if (shouldCancel && shouldCancel()) return std::nullopt;
        if (lock.try_lock_for(milliseconds(10))) return mappingGeneration();
    } while (steady_clock::now() < deadline);
    return std::nullopt;
}

uint32_t ContentIndex::pruneStaleEntries(const std::unordered_set<uint32_t>& validFileIndices) {
    std::unique_lock lock(mutex_);

    std::vector<uint32_t> toRemove;
    for (auto& [fileIdx, info] : fileInfos_) {
        if (validFileIndices.find(fileIdx) == validFileIndices.end()) {
            toRemove.push_back(fileIdx);
        }
    }

    for (uint32_t idx : toRemove) {
        removeFileInternal(idx);
    }

    return static_cast<uint32_t>(toRemove.size());
}

std::vector<std::pair<uint32_t, ContentFileInfo>> ContentIndex::removeByPathPrefix(
    const std::string& pathPrefix) {
    std::unique_lock lock(mutex_);
    std::vector<std::pair<uint32_t, ContentFileInfo>> removed;
    const std::string childPrefix = pathPrefix == "/" ? "/" : pathPrefix + "/";
    for (const auto& [fileIndex, info] : fileInfos_) {
        if (info.fullPath == pathPrefix || info.fullPath.rfind(childPrefix, 0) == 0) {
            removed.emplace_back(fileIndex, info);
        }
    }
    for (const auto& [fileIndex, _] : removed) {
        removeFileInternal(fileIndex);
    }
    return removed;
}

bool ContentIndex::isFileIndexed(uint32_t fileIndex) const {
    std::shared_lock lock(mutex_);
    return fileInfos_.count(fileIndex) > 0;
}

std::vector<uint32_t> ContentIndex::getIndexedFileIndices() const {
    std::shared_lock lock(mutex_);
    std::vector<uint32_t> result;
    result.reserve(fileInfos_.size());
    for (const auto& [idx, _] : fileInfos_) {
        result.push_back(idx);
    }
    return result;
}

void ContentIndex::insertFileInfo(uint32_t fileIndex, uint64_t contentHash,
                                  std::vector<Trigram>&& trigrams, time_t lastModTime,
                                  std::string fullPath, timespec lastChangeTime) {
    std::unique_lock lock(mutex_);

    // Remove old if exists
    removeFileInternal(fileIndex);

    // Add to inverted index (sorted insertion for O(n+m) set_intersection)
    for (Trigram tri : trigrams) {
        auto& list = invertedIndex_[tri];
        auto pos = std::lower_bound(list.begin(), list.end(), fileIndex);
        if (pos == list.end() || *pos != fileIndex) {
            list.insert(pos, fileIndex);
        }
    }

    ContentFileInfo info;
    info.fullPath = std::move(fullPath);
    info.contentHash = contentHash;
    info.trigrams = std::move(trigrams);
    info.lastModTime = lastModTime;
    info.needsRead = lastModTime == 0;
    info.lastChangeTime = lastChangeTime;
    fileInfos_[fileIndex] = std::move(info);
}

bool ContentIndex::getFileInfo(uint32_t fileIndex, ContentFileInfo& info) const {
    std::shared_lock lock(mutex_);
    auto it = fileInfos_.find(fileIndex);
    if (it == fileInfos_.end()) return false;
    info = it->second;
    return true;
}

std::string ContentIndex::indexedFilePath(uint32_t fileIndex) const {
    std::shared_lock lock(mutex_);
    const auto it = fileInfos_.find(fileIndex);
    return it == fileInfos_.end() ? std::string{} : it->second.fullPath;
}

// --- Querying ---

std::vector<ContentMatch> ContentIndex::query(const std::string& keyword,
                                              uint32_t maxResults,
                                              const PathResolver& resolvePath,
                                              const std::function<bool()>& shouldCancel,
                                              const std::function<bool(uint32_t)>& preferCandidate) const {
    if (keyword.empty()) return {};

    const std::string lowerKey = me::literalSearchKey(keyword);
    if (lowerKey.empty()) return {};

    std::shared_lock lock(mutex_);
    const uint64_t maxVerificationBytes = maxFileSize_;
    const uint64_t generation = mappingGeneration();
    if (generation & 1U) return {};

    std::vector<uint32_t> candidates;

    if (lowerKey.size() >= 3) {
        // Extract trigrams from keyword
        auto keyTrigrams = extractTrigrams(lowerKey);
        if (keyTrigrams.empty()) return {};

        // Find the trigram with the smallest posting list (for efficiency)
        const std::vector<uint32_t>* smallest = nullptr;
        for (Trigram tri : keyTrigrams) {
            auto it = invertedIndex_.find(tri);
            if (it == invertedIndex_.end()) {
                // This trigram doesn't exist in any file — no matches possible
                return {};
            }
            if (!smallest || it->second.size() < smallest->size()) {
                smallest = &it->second;
            }
        }

        if (!smallest) return {};

        // Collect all posting list pointers, sorted by size (smallest first)
        struct PostingRef {
            const std::vector<uint32_t>* list;
        };
        std::vector<PostingRef> postings;
        postings.reserve(keyTrigrams.size());
        for (Trigram tri : keyTrigrams) {
            auto it = invertedIndex_.find(tri);
            if (it == invertedIndex_.end()) return {};
            postings.push_back({&it->second});
        }
        std::sort(postings.begin(), postings.end(),
                  [](const PostingRef& a, const PostingRef& b) {
                      return a.list->size() < b.list->size();
                  });

        // Sorted set_intersection across all posting lists
        candidates.assign(postings[0].list->begin(), postings[0].list->end());
        std::vector<uint32_t> temp;
        for (size_t i = 1; i < postings.size() && !candidates.empty(); i++) {
            me::intersectSortedPostingLists(candidates, *postings[i].list, temp);
            candidates.swap(temp);
        }
    } else {
        // A short key in a file of three or more bytes must occur inside at
        // least one trigram. Union those postings and the shorter file keys.
        std::unordered_set<uint32_t> uniqueCandidates;
        for (const auto& [posting, files] : invertedIndex_) {
            if (shouldCancel && shouldCancel()) return {};
            if (!postingMatchesShortKey(posting, lowerKey)) continue;
            for (size_t i = 0; i < files.size(); ++i) {
                if ((i & 1023) == 0 && shouldCancel && shouldCancel()) return {};
                uniqueCandidates.insert(files[i]);
            }
        }
        candidates.assign(uniqueCandidates.begin(), uniqueCandidates.end());
        std::sort(candidates.begin(), candidates.end());
    }

    lock.unlock();
    if (preferCandidate) {
        std::stable_partition(candidates.begin(), candidates.end(), [&](uint32_t fileIndex) {
            return (!shouldCancel || !shouldCancel()) && preferCandidate(fileIndex);
        });
    }

    std::vector<ContentMatch> results;
    const size_t kVerificationBatchSize = lowerKey.size() < 3 ? 4 : 32;
    if (maxResults > 0) results.reserve(std::min<size_t>(candidates.size(), maxResults));

    for (size_t base = 0; base < candidates.size(); base += kVerificationBatchSize) {
        if (shouldCancel && shouldCancel()) break;
        if (maxResults > 0 && results.size() >= maxResults) break;

        const size_t count = std::min(kVerificationBatchSize, candidates.size() - base);
        // Copy only the batch being verified. Recheck the mapping generation
        // before using file IDs captured under the earlier index lock.
        std::vector<std::optional<std::string>> paths(count);
        {
            std::shared_lock batchLock(mutex_);
            if (mappingGeneration() != generation) return {};
            for (size_t i = 0; i < count; ++i) {
                auto info = fileInfos_.find(candidates[base + i]);
                if (info != fileInfos_.end()) paths[i] = info->second.fullPath;
            }
        }
        struct VerificationBatch {
            explicit VerificationBatch(size_t size) : matches(size), valid(size, 0) {}
            std::vector<ContentMatch> matches;
            std::vector<uint8_t> valid;
        };
        auto batch = std::make_shared<VerificationBatch>(count);
        auto verifyCandidate = [&](size_t i) {
            if (shouldCancel && shouldCancel()) return;
            if (!paths[i]) return;
            const uint32_t fileIdx = candidates[base + i];
            auto& fullPath = *paths[i];
            if (!resolvePath || !resolvePath(fileIdx, fullPath)) return;
            if (fullPath.empty()) return;

            uint32_t offset = 0;
            std::string snippet = generateSnippet(
                fullPath, keyword, offset, 80, maxVerificationBytes, true, shouldCancel);
            if (snippet.empty()) return;

            batch->matches[i].fileIndex = fileIdx;
            batch->matches[i].snippet = std::move(snippet);
            batch->matches[i].matchOffset = offset;
            batch->valid[i] = 1;
        };
        using VerifyCandidate = decltype(verifyCandidate);
        dispatch_apply_f(count, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                         &verifyCandidate, [](void* context, size_t i) {
            (*static_cast<VerifyCandidate*>(context))(i);
        });

        for (size_t i = 0; i < count; ++i) {
            if (!batch->valid[i]) continue;
            results.push_back(std::move(batch->matches[i]));
            if (maxResults > 0 && results.size() >= maxResults) break;
        }
    }

    if ((shouldCancel && shouldCancel()) || mappingGeneration() != generation) return {};
    return results;
}

// --- Stats ---

uint32_t ContentIndex::indexedFileCount() const {
    std::shared_lock lock(mutex_);
    return static_cast<uint32_t>(fileInfos_.size());
}

// --- Persistence ---

static bool readU32(FILE* f, uint32_t& v) {
    return fread(&v, sizeof(uint32_t), 1, f) == 1;
}

static bool readU64(FILE* f, uint64_t& v) {
    return fread(&v, sizeof(uint64_t), 1, f) == 1;
}

bool ContentIndex::saveToFile(const std::string& path) const {
    std::shared_lock lock(mutex_);

    std::string tmpPath = path + ".tmp";
    FILE* f = fopen(tmpPath.c_str(), "wb");
    if (!f) return false;

    bool ok = true;
    auto safeWrite = [&](const void* ptr, size_t size, size_t count) {
        if (ok && fwrite(ptr, size, count, f) != count) ok = false;
    };

    // Header
    safeWrite(CONTENT_MAGIC, 1, 4);
    uint32_t version = CONTENT_FORMAT_VERSION;
    safeWrite(&version, sizeof(uint32_t), 1);

    safeWrite(&maxFileSize_, sizeof(uint64_t), 1);
    // Keep a legacy zero-entry list distinct from a deliberately empty policy.
    uint32_t extensionCount = extensions_.empty() ? 1 : static_cast<uint32_t>(extensions_.size());
    safeWrite(&extensionCount, sizeof(uint32_t), 1);
    auto writeExtension = [&](std::string_view ext) {
        uint32_t length = static_cast<uint32_t>(ext.size());
        safeWrite(&length, sizeof(uint32_t), 1);
        if (length > 0) safeWrite(ext.data(), 1, length);
    };
    if (extensions_.empty()) {
        writeExtension(noFileTypesToken);
    } else {
        for (const auto& ext : extensions_) writeExtension(ext);
    }

    // File count
    uint32_t fileCount = static_cast<uint32_t>(fileInfos_.size());
    safeWrite(&fileCount, sizeof(uint32_t), 1);

    // Per-file: fallback fileIndex + stable path + content metadata.
    for (const auto& [fileIndex, info] : fileInfos_) {
        if (!ok) break;
        safeWrite(&fileIndex, sizeof(uint32_t), 1);
        uint32_t pathLen = static_cast<uint32_t>(info.fullPath.size());
        safeWrite(&pathLen, sizeof(uint32_t), 1);
        if (pathLen > 0) safeWrite(info.fullPath.data(), 1, pathLen);
        safeWrite(&info.contentHash, sizeof(uint64_t), 1);
        uint32_t triCount = static_cast<uint32_t>(info.trigrams.size());
        safeWrite(&triCount, sizeof(uint32_t), 1);
        if (triCount > 0) {
            safeWrite(info.trigrams.data(), sizeof(Trigram), triCount);
        }
        const int64_t timestamps[] = {static_cast<int64_t>(info.cachedModTime()),
            static_cast<int64_t>(info.lastChangeTime.tv_sec),
            static_cast<int64_t>(info.lastChangeTime.tv_nsec)};
        safeWrite(timestamps, sizeof(int64_t), 3);
    }

    if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) ok = false;
    if (fclose(f) != 0) ok = false;

    if (!ok) {
        remove(tmpPath.c_str());
        return false;
    }

    if (rename(tmpPath.c_str(), path.c_str()) != 0) {
        remove(tmpPath.c_str());
        return false;
    }
    return PathUtils::syncParentDirectory(path);
}

bool ContentIndex::loadFromFile(const std::string& path, const IndexResolver& resolveIndex) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;

    // Verify magic
    char magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, CONTENT_MAGIC, 4) != 0) {
        fclose(f);
        return false;
    }

    uint32_t version;
    if (!readU32(f, version) ||
        (version != CONTENT_FORMAT_VERSION && version != LEGACY_CONTENT_FORMAT_VERSION)) {
        fclose(f);
        return false;
    }

    uint64_t loadedMaxFileSize = 0;
    if (!readU64(f, loadedMaxFileSize) || loadedMaxFileSize == 0 ||
        loadedMaxFileSize > 100ULL * 1024 * 1024) {
        fclose(f);
        return false;
    }
    uint32_t extensionCount = 0;
    if (!readU32(f, extensionCount) || extensionCount > 10000) {
        fclose(f);
        return false;
    }
    std::unordered_set<std::string> loadedExtensions;
    for (uint32_t i = 0; i < extensionCount; ++i) {
        uint32_t length = 0;
        if (!readU32(f, length) || length == 0 || length > 64) {
            fclose(f);
            return false;
        }
        std::string ext(length, '\0');
        if (fread(ext.data(), 1, length, f) != length) {
            fclose(f);
            return false;
        }
        loadedExtensions.insert(std::move(ext));
    }

    uint32_t fileCount;
    if (!readU32(f, fileCount)) {
        fclose(f);
        return false;
    }

    // The v4 settings header is still usable. Its lowercase postings cannot
    // answer folded or short queries reliably and are rebuilt from the files.
    if (version == LEGACY_CONTENT_FORMAT_VERSION) fileCount = 0;

    long entriesStart = ftell(f);
    if (entriesStart < 0 || fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long fileEnd = ftell(f);
    if (fileEnd < entriesStart || fseek(f, entriesStart, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    constexpr uint64_t kTimestampBytes = 3 * sizeof(int64_t);
    constexpr uint64_t kMinimumEntryBytes = 4 + 4 + 8 + 4 + kTimestampBytes;
    constexpr uint32_t kMaxReasonableCount = 10'000'000;
    uint64_t remainingBytes = static_cast<uint64_t>(fileEnd - entriesStart);
    if (fileCount > kMaxReasonableCount ||
        static_cast<uint64_t>(fileCount) > remainingBytes / kMinimumEntryBytes) {
        std::cerr << "[ContentIndex] Corrupt index: fileCount=" << fileCount << " exceeds limit\n";
        fclose(f);
        return false;
    }

    // Validate the complete entry layout and estimate the expanded in-memory
    // representation before allocating vectors and hash tables. Each trigram is
    // retained both per file and in a posting list, with allocator overhead.
    const uint64_t loadMemoryBudget = contentIndexLoadMemoryBudget();
    uint64_t estimatedMemory = 0;
    for (uint32_t i = 0; i < fileCount; ++i) {
        uint32_t ignoredIndex = 0;
        uint32_t pathLen = 0;
        if (!readU32(f, ignoredIndex) || !readU32(f, pathLen) || pathLen > 1024 * 1024) {
            fclose(f);
            return false;
        }
        if (fseek(f, static_cast<long>(pathLen), SEEK_CUR) != 0) {
            fclose(f);
            return false;
        }
        uint64_t ignoredHash = 0;
        uint32_t triCount = 0;
        if (!readU64(f, ignoredHash) || !readU32(f, triCount) || triCount > 1'000'000) {
            fclose(f);
            return false;
        }
        const uint64_t entryMemory = kEstimatedFileInfoBytes + pathLen +
            static_cast<uint64_t>(triCount) * kEstimatedBytesPerTrigram;
        if (entryMemory > loadMemoryBudget - estimatedMemory) {
            std::cerr << "[ContentIndex] Index exceeds load memory budget ("
                      << (loadMemoryBudget >> 20) << " MB)\n";
            fclose(f);
            return false;
        }
        estimatedMemory += entryMemory;
        const uint64_t trigramBytes = static_cast<uint64_t>(triCount) * sizeof(Trigram);
        long current = ftell(f);
        if (current < 0 || current > fileEnd || trigramBytes + kTimestampBytes >
                static_cast<uint64_t>(fileEnd - current) ||
            fseek(f, static_cast<long>(trigramBytes + kTimestampBytes), SEEK_CUR) != 0) {
            fclose(f);
            return false;
        }
    }
    if (fseek(f, entriesStart, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }

    // Read all file entries
    std::unordered_map<uint32_t, ContentFileInfo> newFileInfos;
    std::unordered_map<Trigram, std::vector<uint32_t>> newInvertedIndex;
    newFileInfos.reserve(fileCount);

    for (uint32_t i = 0; i < fileCount; i++) {
        uint32_t fileIndex;
        uint32_t pathLen;
        uint64_t contentHash;
        uint32_t triCount;

        if (!readU32(f, fileIndex) || !readU32(f, pathLen) || pathLen > 1024 * 1024) {
            fclose(f);
            return false;
        }
        std::string fullPath(pathLen, '\0');
        if (pathLen > 0 && fread(fullPath.data(), 1, pathLen, f) != pathLen) {
            fclose(f);
            return false;
        }
        if (!readU64(f, contentHash) || !readU32(f, triCount)) {
            fclose(f);
            return false;
        }

        // Sanity limit
        if (triCount > 1000000) {
            fclose(f);
            return false;
        }

        std::vector<Trigram> trigrams(triCount);
        if (triCount > 0 && fread(trigrams.data(), sizeof(Trigram), triCount, f) != triCount) {
            fclose(f);
            return false;
        }

        int64_t timestamps[3];
        if (fread(timestamps, sizeof(int64_t), 3, f) != 3 ||
            timestamps[2] < 0 || timestamps[2] >= 1'000'000'000) {
            fclose(f);
            return false;
        }

        ContentFileInfo info;
        info.fullPath = fullPath;
        info.contentHash = contentHash;
        info.trigrams = std::move(trigrams);
        info.lastModTime = static_cast<time_t>(timestamps[0]);
        info.needsRead = info.lastModTime == 0;
        info.lastChangeTime = {static_cast<time_t>(timestamps[1]), static_cast<long>(timestamps[2])};
        uint32_t resolvedIndex = fileIndex;
        if (resolveIndex) {
            resolvedIndex = resolveIndex(fullPath);
            if (resolvedIndex == UINT32_MAX) continue;
        }
        newFileInfos[resolvedIndex] = std::move(info);
        for (Trigram tri : newFileInfos[resolvedIndex].trigrams) {
            newInvertedIndex[tri].push_back(resolvedIndex);
        }
    }

    fclose(f);

    // Sort all posting lists for binary search during query
    for (auto& [tri, list] : newInvertedIndex) {
        std::sort(list.begin(), list.end());
    }

    // Swap into live data
    std::unique_lock lock(mutex_);
    invertedIndex_ = std::move(newInvertedIndex);
    fileInfos_ = std::move(newFileInfos);
    // Migrate the old opt-in default: an empty persisted list made content
    // search silently index nothing even after users enabled it and chose roots.
    if (loadedExtensions.empty()) {
        for (const auto& ext : defaultExtensions()) loadedExtensions.insert(ext);
    }
    loadedExtensions.erase(noFileTypesToken);
    extensions_ = std::move(loadedExtensions);
    maxFileSize_ = loadedMaxFileSize;

    return true;
}
