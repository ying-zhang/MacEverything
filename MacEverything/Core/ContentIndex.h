#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <optional>
#include <cstdio>
#include <functional>
#include <atomic>

/// A trigram packs three consecutive UTF-8 bytes into the low 24 bits.
using Trigram = uint32_t;

/// Result of a content search query.
struct ContentMatch {
    uint32_t fileIndex;       // index into SearchEngine's SoA columns
    std::string snippet;      // ~200 chars context around match
    uint32_t matchOffset;     // byte offset of match in file
};

/// Per-file content indexing metadata.
struct ContentFileInfo {
    std::string fullPath;      // stable persistence identity across fileIndex remaps
    uint64_t contentHash;     // simple hash of file content for change detection
    std::vector<Trigram> trigrams; // all trigrams extracted from this file
    time_t lastModTime = 0;   // file modification time for incremental indexing
    timespec lastChangeTime{}; // populated by a verified read; zero means unavailable
    bool needsRead = false;    // retry a transient failure even with unchanged timestamps

    // Zero already means the cached timestamp cannot justify skipping a read.
    time_t cachedModTime() const { return needsRead ? 0 : lastModTime; }
};

enum ContentIndexUpdate {
    Unchanged,
    Upserted,
    Removed,
};

/// Trigram-based inverted index for full-text content search.
///
/// Indexes file contents by extracting all 3-byte trigrams and building
/// an inverted index mapping each trigram to the set of fileIndices that contain it.
/// Query: extract trigrams from keyword → intersect posting lists → verify matches by re-reading files.
class ContentIndex {
public:
    ContentIndex();
    ~ContentIndex() = default;

    // --- Indexing ---

    /// Index a single file's content. Reads the file, extracts trigrams, updates inverted index.
    /// Reports whether the entry was unchanged, upserted, or removed after validation.
    /// A scanner observation also validates the status change time before skipping I/O.
    ContentIndexUpdate indexFile(uint32_t fileIndex, const std::string& fullPath,
                                 time_t modTime = 0, const timespec* observedChangeTime = nullptr,
                                 bool forceRead = false);

    /// Remove a file from the content index.
    void removeFile(uint32_t fileIndex);

    /// Check if a file is already indexed.
    bool isFileIndexed(uint32_t fileIndex) const;

    // --- Querying ---

    /// Search for files containing the keyword. Returns matches with snippets.
    /// The resolver receives a stable path copied under the index lock. It
    /// runs outside that lock and can reject the candidate before file I/O.
    using PathResolver = std::function<bool(uint32_t fileIndex, std::string& fullPath)>;
    std::vector<ContentMatch> query(const std::string& keyword, uint32_t maxResults,
                                    const PathResolver& resolvePath,
                                    const std::function<bool()>& shouldCancel = {},
                                    const std::function<bool(uint32_t)>& preferCandidate = {}) const;

    // --- Configuration ---

    /// Common plain-text extensions and known extensionless text filenames.
    static const std::vector<std::string>& defaultExtensions();
    /// Token enabling arbitrary extensionless files (binary detection still applies).
    static constexpr const char* extensionlessToken = "__no_extension__";
    /// Persist an explicitly empty GUI selection, distinct from legacy defaults.
    static constexpr const char* noFileTypesToken = "__no_file_types__";

    /// Set allowed file extensions (lowercase, without dot). Empty disables indexing.
    void setExtensions(const std::vector<std::string>& exts);

    /// Set maximum file size to index (bytes). Default 1MB.
    void setMaxFileSize(uint64_t bytes);

    /// Get current extensions list.
    std::vector<std::string> getExtensions() const;

    /// Get current max file size.
    uint64_t getMaxFileSize() const;

    // --- Persistence ---

    /// Save the entire content index to a binary file.
    bool saveToFile(const std::string& path) const;

    /// Load the content index from a binary file.
    using IndexResolver = std::function<uint32_t(const std::string& fullPath)>;
    bool loadFromFile(const std::string& path, const IndexResolver& resolveIndex = {});

    // --- Stats ---

    /// Number of indexed files.
    uint32_t indexedFileCount() const;

    // --- Low-level access for persistence layer ---

    /// Get the ContentFileInfo for a specific file (for WAL serialization).
    bool getFileInfo(uint32_t fileIndex, ContentFileInfo& info) const;
    std::string indexedFilePath(uint32_t fileIndex) const;

    /// Directly insert file info (for WAL replay / load).
    void insertFileInfo(uint32_t fileIndex, uint64_t contentHash, std::vector<Trigram>&& trigrams,
                        time_t lastModTime = 0, std::string fullPath = {}, timespec lastChangeTime = {});

    /// Directly remove file info and update inverted index.
    void removeFileInternal(uint32_t fileIndex);

    /// Remap fileIndices after SearchEngine compaction. Thread-safe.
    void remapFileIndices(const std::unordered_map<uint32_t, uint32_t>& remap);

    /// Mark the interval in which SearchEngine indices and content indices may differ.
    /// Callers must begin before compacting SearchEngine and end after remapping this index.
    void beginFileIndexRemap();
    bool tryBeginFileIndexRemap();
    void endFileIndexRemap();
    // Reserve the writer before inspecting metadata. Mark instability only
    // when the caller actually invalidates or compacts record IDs.
    std::unique_lock<std::shared_timed_mutex> acquireFileIndexRemapLease() {
        return std::unique_lock<std::shared_timed_mutex>(remapMutex_);
    }
    void markFileIndexRemapStarted();
    void markFileIndexRemapFinished();
    std::shared_lock<std::shared_timed_mutex> acquireFileIndexMappingLease() {
        return std::shared_lock<std::shared_timed_mutex>(remapMutex_);
    }
    std::optional<uint64_t> waitForStableMapping(const std::function<bool()>& shouldCancel);
    uint64_t mappingGeneration() const {
        return mappingGeneration_.load(std::memory_order_acquire);
    }

    /// Remove content entries whose fileIndex points to a non-regular-file record
    /// in the search engine (e.g., after search engine compaction shifted indices).
    /// Returns the number of pruned entries.
    uint32_t pruneStaleEntries(const std::unordered_set<uint32_t>& validFileIndices);

    std::vector<std::pair<uint32_t, ContentFileInfo>> removeByPathPrefix(
        const std::string& pathPrefix);

    /// Return the list of fileIndex keys currently in the content index. Thread-safe.
    std::vector<uint32_t> getIndexedFileIndices() const;

    // --- Helpers (public for testing) ---

    /// Check if a filename has an allowed extension.
    bool hasAllowedExtension(const std::string& filename) const;

    /// Extract all trigrams from text (lowercased).
    static std::vector<Trigram> extractTrigrams(const std::string& text);

    /// Pack 3 bytes into a Trigram.
    static inline Trigram makeTrigram(uint8_t a, uint8_t b, uint8_t c) {
        return (static_cast<uint32_t>(a) << 16) |
               (static_cast<uint32_t>(b) << 8)  |
               static_cast<uint32_t>(c);
    }

    /// Generate a snippet showing the keyword in context.
    /// Reads the file and finds the first occurrence of keyword, returning surrounding text.
    static std::string generateSnippet(const std::string& path,
                                       const std::string& keyword,
                                       uint32_t& outOffset,
                                       uint32_t contextChars = 80,
                                       uint64_t maxReadBytes = 1 * 1024 * 1024,
                                       bool requireWholeFileWithinLimit = false,
                                       const std::function<bool()>& shouldCancel = {});

    using FileReader = size_t (*)(char*, size_t, FILE*);
    void setFileReaderForTests(FileReader reader) { fileReaderForTests_.store(reader); }

private:
    // Inverted index: trigram → sorted list of fileIndices
    std::unordered_map<Trigram, std::vector<uint32_t>> invertedIndex_;

    // Per-file info: fileIndex → content hash + trigrams
    std::unordered_map<uint32_t, ContentFileInfo> fileInfos_;

    // Configuration
    std::unordered_set<std::string> extensions_;
    uint64_t maxFileSize_ = 1 * 1024 * 1024; // 1MB

    mutable std::shared_mutex mutex_;
    std::shared_timed_mutex remapMutex_;
    // Even values are stable; odd values mean a cross-index remap is in progress.
    std::atomic<uint64_t> mappingGeneration_{0};
    std::atomic<FileReader> fileReaderForTests_{nullptr};

    // Lock-free version for internal use (caller must hold mutex_)
    bool hasAllowedExtensionLocked(const std::string& filename) const;

    // Internal: read file and check for binary in a single open/read pass.
    // A disengaged optional means a failed/incomplete read. Empty text
    // means the file was read or inspected and is definitively ineligible.
    std::optional<std::string> readFileIfText(const std::string& path,
                                              uint64_t maxSize, timespec& changeTime) const;

    // Internal: compute a simple hash of content
    static uint64_t hashContent(const std::string& content);
};
