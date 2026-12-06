#pragma once
#include "FileRecord.h"
#include "ContentIndex.h" // for Trigram type and extractTrigrams/makeTrigram
#include "StringPool.h"
#include "SIMDSearch.h"
#include <vector>
#include <string>
#include <string_view>
#include <cstdint>
#include <cstdio>
#include <shared_mutex>
#include <unordered_map>
#include <atomic>
#include <memory>
#include <map>
#include <set>
#include <mutex>
#include <utility>

#include "IndexWAL.h"
#include "QueryAST.h"
#include "StructuredQueryParser.h"

/// Deduplication table for directory path strings.
/// Interns unique paths and returns a compact uint32_t index.
class PathTable {
public:
    /// Look up or insert a path, returning its index.
    uint32_t intern(const std::string& path) {
        auto it = lookup_.find(path);
        if (it != lookup_.end()) return it->second;
        uint32_t idx = static_cast<uint32_t>(paths_.size());
        paths_.push_back(path);
        lookup_[path] = idx;
        return idx;
    }

    /// Resolve an index back to its path string.
    /// Returns empty string if index is out of range.
    const std::string& resolve(uint32_t index) const {
        static const std::string empty;
        if (index >= paths_.size()) return empty;
        return paths_[index];
    }

    /// Number of unique paths stored.
    uint32_t size() const { return static_cast<uint32_t>(paths_.size()); }

    /// Clear all entries.
    void clear() { paths_.clear(); lookup_.clear(); }

    PathTable() = default;
    PathTable(PathTable&&) = default;
    PathTable& operator=(PathTable&&) = default;
    PathTable(const PathTable&) = default;
    PathTable& operator=(const PathTable&) = default;

private:
    std::vector<std::string> paths_;                    // index -> path
    std::unordered_map<std::string, uint32_t> lookup_;  // path -> index
};

/// Metadata stored in the index header (v3+). Extensible key-value pairs.
struct IndexMetadata {
    uint32_t formatVersion = 0; // populated on load
    int64_t  timestamp = 0;     // creation timestamp (seconds since epoch)
    uint64_t lastEventId = 0;   // FSEvents stream ID for incremental replay
    std::map<std::string, std::string> extra; // extensible key-value pairs

    // Well-known metadata keys
    static constexpr const char* kScanRoot     = "scan_root";      // e.g. "/"
    static constexpr const char* kAppVersion   = "app_version";
    static constexpr const char* kOSVersion    = "os_version";     // e.g. "14.5"
    static constexpr const char* kRecordFormat = "record_format";  // e.g. "v2_inode"
};

/// Detailed timing breakdown from a search query.
struct QueryTimingInfo {
    double totalMs = 0;
    double lockWaitMs = 0;
    double trigramMs = 0;     // trigram index lookup (trigram path only)
    double phase1Ms = 0;      // name verification (trigram path only)
    double phase2Ms = 0;      // path-only match / NEON full scan
    double sortMs = 0;
    double lockHeldMs = 0;
    size_t totalRecords = 0;
    size_t candidates = 0;    // trigram candidates count
    size_t nameMatches = 0;   // phase1 results (name matches)
    size_t pathMatches = 0;   // phase2 results (path-only matches)
    size_t resultCount = 0;
    bool usedTrigram = false;
    std::string searchPath;   // "trigram", "trigram-split", or "linear"
};

/// Optional controls for one `queryAdvanced` call.
/// `restrictIds` is a verified superset from an earlier plain substring query.
/// `capturedIds` receives every match, separate from the ranked `maxResults` window.
struct QueryCandidateScope {
    const std::vector<uint32_t>* restrictIds = nullptr;
    uint64_t restrictEpoch = 0;
    std::vector<uint32_t>* capturedIds = nullptr;
    size_t captureLimit = 2000000;
    bool captureExceeded = false;
    bool cancelled = false;
    uint64_t observedEpoch = 0;
    bool usedNarrow = false;
};

/// Bundled cancellation context passed through query call chain.
struct QueryCancelCtx {
    const std::atomic<uint64_t>* gen;
    uint64_t myGen;
    bool cancelled() const {
        return gen->load(std::memory_order_relaxed) != myGen;
    }
};

struct SearchEngineOptions {
    bool enablePinyinInitials = true;
    bool enablePathTrigramIndex = true;
    bool enablePathIndex = true;

    static SearchEngineOptions compressedMemoryMode() {
        SearchEngineOptions opts;
        opts.enablePinyinInitials = false;
        opts.enablePathTrigramIndex = false;
        opts.enablePathIndex = true;
        return opts;
    }

    static SearchEngineOptions lowMemoryMode() {
        return compressedMemoryMode();
    }
};

class SearchEngine {
public:
    explicit SearchEngine(SearchEngineOptions options = {}) : options_(options) {}

    const SearchEngineOptions& options() const { return options_; }

    /// Metadata shared with content search may lie outside the filename scope.
    /// Empty roots keep standalone SearchEngine users unrestricted.
    void setFilenameScope(std::vector<std::string> roots, std::vector<std::string> excludedPaths,
                          bool includeSystem = true,
                          std::vector<std::string> systemAllowedPaths = {});


    struct MemoryBreakdown {
        size_t origNamePoolBytes = 0;
        size_t namePoolBytes = 0;
        size_t pinyinInitialsPoolBytes = 0;
        size_t pathPoolBytes = 0;
        size_t pathIndicesBytes = 0;
        size_t typesBytes = 0;
        size_t sizesBytes = 0;
        size_t modTimesBytes = 0;
        size_t inodesBytes = 0;
        size_t devIdsBytes = 0;
        size_t pathIndexEntries = 0;
        size_t pathIndexApproxBytes = 0;
        size_t pathLookupEntries = 0;
        size_t pathLookupApproxBytes = 0;
        size_t lowerPathLookupEntries = 0;
        size_t lowerPathLookupApproxBytes = 0;
        size_t nameTrigramEntries = 0;
        size_t nameTrigramApproxBytes = 0;
        size_t nameTrigramPostingBytes = 0;
        size_t pinyinTrigramEntries = 0;
        size_t pinyinTrigramApproxBytes = 0;
        size_t pinyinTrigramPostingBytes = 0;
        size_t pathTrigramEntries = 0;
        size_t pathTrigramApproxBytes = 0;
        size_t pathTrigramPostingBytes = 0;
        size_t pathIdxToRecordsBytes = 0;
        size_t extensionIndexEntries = 0;
        size_t extensionIndexApproxBytes = 0;
        size_t extensionIndexPostingBytes = 0;
        size_t cjkBigramEntries = 0;
        size_t cjkBigramApproxBytes = 0;
        size_t cjkBigramPostingBytes = 0;
        size_t totalApproxBytes = 0;
    };

    MemoryBreakdown memoryBreakdown() const;

    /// Takes ownership of scanned records and pre-computes lowercase names.
    void loadRecords(std::vector<FileRecord>&& records);

    /// v5 fast-path load: accepts pre-separated data from on-disk path dictionary.
    /// Skips toLower of names and path dedup since they are pre-computed.
    void loadRecordsV5(std::vector<FileRecord>&& records,
                       std::vector<std::string>&& lowerNames,
                       std::vector<uint32_t>&& pathIndices,
                       StringPool&& pathDict,
                       StringPool&& lowerPathDict);

    /// v6 fast-path load: accepts pre-separated SoA columns and StringPools.
    /// Only builds pathIndex_ (required for mutations). Trigram indices deferred to Phase 2.
    void loadRecordsV6(StringPool&& origNamePool,
                       StringPool&& namePool,
                       std::vector<uint32_t>&& pathIndices,
                       StringPool&& pathPool,
                       std::vector<uint8_t>&& types,
                       std::vector<uint64_t>&& sizes,
                       std::vector<int64_t>&& modTimes,
                       std::vector<uint64_t>&& inodes,
                       std::vector<int32_t>&& devIds);

    /// Complete Phase 2 of two-stage startup: build trigram indices in background,
    /// then swap under lock and replay mutations that occurred during build.
    void completePhase2();

    /// Whether Phase 2 is pending (trigram indices not yet built).
    bool isPhase2Pending() const { return phase2Pending_.load(std::memory_order_acquire); }

    /// Snapshot data for v6 serialization (thread-safe).
    struct V6Snapshot {
        StringPool origNamePool;  // original-case names
        StringPool namePool;      // lowercase names
        std::vector<uint32_t> pathIndices;
        StringPool pathPool;
        std::vector<uint8_t> types;
        std::vector<uint64_t> sizes;
        std::vector<int64_t> modTimes;
        std::vector<uint64_t> inodes;
        std::vector<int32_t> devIds;
        uint32_t liveCount;
    };
    V6Snapshot snapshotForV6() const;

    /// Case-insensitive substring search. Returns indices into the records array.
    /// If maxResults > 0, the returned window is the best maxResults matches.
    /// Matching still covers the whole candidate set. If useTrigram is false,
    /// bypasses trigram index and does NEON full scan.
    std::vector<uint32_t> query(const std::string& keyword, uint32_t maxResults = 0,
                                bool useTrigram = true, uint64_t sessionId = 0) const;

    /// Same as query() but also populates timing breakdown.
    std::vector<uint32_t> query(const std::string& keyword, uint32_t maxResults,
                                bool useTrigram, QueryTimingInfo& timing,
                                uint64_t sessionId = 0) const;

    /// Advanced query: evaluate an AST with boolean operators, quoted phrases,
    /// and filter nodes. Uses trigram index for TERM nodes, then applies
    /// AND/OR/NOT logic. Called automatically by query() when advanced syntax
    /// is detected.
    std::vector<uint32_t> queryAdvanced(const std::string& input, uint32_t maxResults,
                                         bool useTrigram, QueryTimingInfo& timing,
                                         uint64_t myGen = 0,
                                         const std::atomic<uint64_t>* genPtr = nullptr,
                                         QueryCandidateScope* scope = nullptr,
                                         const std::function<bool(uint32_t)>& acceptRecord = {}) const;

    /// Reuse the metadata filter evaluator for content-search candidates.
    /// The AST must contain only metadata FILTER nodes and boolean operators.
    static bool matchesMetadataFilter(const QueryNode& filter, const FileRecord& record);

    /// Literal filename matching for the combined desktop content search.
    std::vector<uint32_t> queryLiteralFilename(const std::string& keyword,
        const std::string& fileFilter, const std::string& pathFilter,
        uint32_t maxResults, uint64_t generation = 0,
        const std::atomic<uint64_t>* cancellation = nullptr) const;

    using FilenameMatcher = std::function<bool(std::string_view)>;
    static FilenameMatcher makeLiteralFilenameMatcher(const std::string& keyword);
    bool matchesFilename(uint32_t index, uint64_t expectedGeneration,
                         const FilenameMatcher& matcher) const;

    /// Cancel in-flight queries for the given session. Lock-free on the generation atomic.
    void cancelSession(uint64_t sessionId) const;

    /// Cancel in-flight queries and remove the session's retained generation state.
    /// The caller must not reuse sessionId after releasing it.
    void releaseSession(uint64_t sessionId) const;

    /// Get or create the generation atomic for a session. Returns {atomicPtr, currentGenValue}.
    std::pair<std::shared_ptr<std::atomic<uint64_t>>, uint64_t>
    acquireSessionGeneration(uint64_t sessionId) const;

    FileRecord getRecord(uint32_t index) const;
    uint32_t recordCount() const;

    // --- Incremental mutation (for FSEvents) ---

    /// Batch mutation operation descriptor.
    struct MutationOp {
        enum Type { REMOVE, UPDATE };
        Type type;
        std::string path;
        FileRecord record;  // only used for UPDATE
        bool retainRegularFileId = false;
    };

    /// Append a new record. Returns the new index. Thread-safe.
    uint32_t addRecord(FileRecord&& record);

    /// Mark record at fullPath as deleted (tombstone). Thread-safe.
    /// Returns true if found and removed.
    bool removeByPath(const std::string& fullPath);

    /// Remove old record at fullPath (if any) and add updated record. Thread-safe.
    void updateByPath(const std::string& fullPath, FileRecord&& updated);

    /// Apply multiple mutations under a single write lock. Thread-safe.
    /// Reduces lock contention compared to calling removeByPath/updateByPath individually.
    void batchMutate(std::vector<MutationOp>&& ops);

    /// Remove all records whose full path starts with the given prefix. Thread-safe.
    /// Returns the number of records removed.
    uint32_t removeByPathPrefix(const std::string& pathPrefix);
    uint32_t removeByPathPrefixCollectingIndices(const std::string& pathPrefix,
                                                 std::vector<uint32_t>* removedIndices);

    /// Batch-replace all records under pathPrefix with freshRecords.
    /// Tombstones old records, adds fresh records, and rebuilds trigram index once.
    /// Returns the number of old records removed. Thread-safe.
    uint32_t batchRescanPrefix(const std::string& pathPrefix,
                               std::vector<FileRecord>&& freshRecords);

    /// Reconcile a complete subtree snapshot without replacing unchanged records.
    /// Returned indices were deleted or superseded; their derived content must
    /// be invalidated. Unchanged records retain their IDs and produce no WAL.
    std::vector<uint32_t> reconcileSubtree(const std::string& pathPrefix,
                                           std::vector<FileRecord>&& freshRecords,
                                           const std::vector<std::string>& unavailableRoots = {},
                                           std::vector<uint32_t>* changedRegularFiles = nullptr,
                                           const std::function<void()>& beforeInvalidation = {});

    /// Replay WAL entries in-place using pathIndex_ for O(1) lookups.
    /// Skips WAL writes (entries came FROM the WAL). Thread-safe.
    void replayWALEntries(std::vector<WALEntry>&& entries);

    /// Number of live (non-tombstoned) records.
    uint32_t liveRecordCount() const { return liveCount_.load(std::memory_order_relaxed); }

    /// Compact in-memory records by removing tombstoned entries.
    /// Rebuilds pathIndex_ and namePool_. Thread-safe.
    /// Returns a mapping from old index → new index for live records.
    /// Returns empty map if nothing was compacted.
    std::unordered_map<uint32_t, uint32_t> compactRecords();

    /// Save live records to a binary file (format v3). Thread-safe.
    /// metadata.extra can contain arbitrary key-value pairs for forward compatibility.
    bool saveToFile(const std::string& filePath, const IndexMetadata& metadata) const;

    /// Legacy overload for backward compatibility.
    bool saveToFile(const std::string& filePath, uint64_t lastEventId = 0) const;

    /// Load records from a binary file (v1, v2, or v3), rebuilding indices. Thread-safe.
    /// outMetadata receives all metadata including formatVersion, timestamp, lastEventId, and extra pairs.
    bool loadFromFile(const std::string& filePath, IndexMetadata* outMetadata = nullptr);

    /// Legacy overload for backward compatibility.
    bool loadFromFile(const std::string& filePath, uint64_t* outLastEventId);

    /// Attach a WAL for logging mutations. Must be already opened.
    void attachWAL(std::shared_ptr<IndexWAL> wal);

    /// Detach the WAL (e.g. before compaction).
    void detachWAL();

    /// Records per page for paged persistence
    static constexpr uint32_t kRecordsPerPage = 1024;

    /// Get the list of dirty page numbers (pages modified since last clearDirtyPages). Thread-safe.
    std::vector<uint32_t> getDirtyPageNumbers() const;

    /// Clear the dirty page bitmap. Thread-safe.
    void clearDirtyPages();

    /// Whether an unacknowledged full rewrite request exists. A generation token
    /// prevents a rewrite from clearing a WAL failure raised while it was writing.
    bool needsFullRewrite() const {
        return fullRewriteGeneration_.load(std::memory_order_acquire) !=
               acknowledgedRewriteGeneration_.load(std::memory_order_acquire);
    }
    uint64_t fullRewriteGeneration() const {
        return fullRewriteGeneration_.load(std::memory_order_acquire);
    }
    void acknowledgeFullRewrite(uint64_t generation);

    /// Monotonically increasing generation counter, incremented on each compaction.
    uint64_t compactionGeneration() const { return compactionGen_.load(std::memory_order_relaxed); }

    /// Return indices of the most recently modified live records, sorted by modTime descending.
    /// Accesses recentCache_ directly under the lock to avoid per-record copy overhead.
    std::vector<uint32_t> recentIndices(uint32_t count) const;

    /// Look up the record index for a given full path. Returns UINT32_MAX if not found.
    uint32_t indexForPath(const std::string& fullPath) const;

    /// Find indexed paths with a filesystem identity. Used only for rename
    /// events to reconcile the old parent when FSEvents reports one side only.
    std::vector<std::string> pathsForFileIdentity(uint64_t inode, int32_t devId) const;

    /// Export a copy of all live records with their paths restored. Thread-safe.
    std::vector<FileRecord> exportRecords() const;

    /// Build the full path from a record's path and name components.
    static std::string makeFullPath(std::string_view path, std::string_view name);

    /// Compute lowercase path on-the-fly from pathPool_ (replaces lowerPathPool_).
    /// Uses the canonical Unicode-aware lowering shared by mutation lookups and queries.
    static inline std::string lowerPathStr(const StringPool& pool, uint32_t pathIdx) {
        return me::toLower(pool.str(pathIdx));
    }

    /// Resolve a record's path via pathPool_. Thread-safe (acquires shared_lock).
    /// Returns by value to prevent dangling references during concurrent compaction.
    std::string resolveRecordPath(uint32_t index) const {
        std::shared_lock lock(mutex_);
        if (index >= pathIndices_.size()) return {};
        return pathPool_.str(pathIndices_[index]);
    }

    /// Batch callback access under a single shared_lock. Reconstructs FileRecord from SoA.
    /// Callback signature: void(uint32_t idx, const FileRecord& record, const std::string& path)
    template<typename Func>
    void forEachRecordWithPath(const std::vector<uint32_t>& indices, Func&& func) const {
        std::shared_lock lock(mutex_);
        for (uint32_t idx : indices) {
            if (idx >= types_.size() || types_[idx] == 0) continue;
            std::string path = pathPool_.str(pathIndices_[idx]);
            FileRecord rec;
            rec.name = origNamePool_.str(idx);
            rec.path = path;
            rec.type = types_[idx];
            rec.size = sizes_[idx];
            rec.modTime = static_cast<time_t>(modTimes_[idx]);
            rec.inode = inodes_[idx];
            rec.devId = devIds_[idx];
            func(idx, rec, path);
        }
    }

    /// Resolve indices only if no compaction has renumbered them since the query.
    template<typename Func>
    bool forEachRecordWithPathIfGeneration(const std::vector<uint32_t>& indices,
                                           uint64_t expectedGeneration,
                                           Func&& func) const {
        std::shared_lock lock(mutex_);
        if (compactionGen_.load(std::memory_order_relaxed) != expectedGeneration) return false;
        for (uint32_t idx : indices) {
            if (idx >= types_.size() || types_[idx] == 0) continue;
            std::string path = pathPool_.str(pathIndices_[idx]);
            FileRecord rec;
            rec.name = origNamePool_.str(idx);
            rec.path = path;
            rec.type = types_[idx];
            rec.size = sizes_[idx];
            rec.modTime = static_cast<time_t>(modTimes_[idx]);
            rec.inode = inodes_[idx];
            rec.devId = devIds_[idx];
            func(idx, rec, path);
        }
        return true;
    }

    /// Batch callback for a contiguous range of records, including tombstones.
    /// Used by PagedIndexWriter to serialize pages with stable index positions.
    /// Callback signature: void(uint32_t idx, const FileRecord& record, const std::string& path)
    template<typename Func>
    void forEachRecordInRange(uint32_t startIdx, uint32_t count, Func&& func) const {
        std::shared_lock lock(mutex_);
        uint32_t end = std::min(startIdx + count, static_cast<uint32_t>(types_.size()));
        for (uint32_t i = startIdx; i < end; i++) {
            std::string path = pathPool_.str(pathIndices_[i]);
            FileRecord rec;
            rec.name = origNamePool_.str(i);
            rec.path = path;
            rec.type = types_[i];
            rec.size = sizes_[i];
            rec.modTime = static_cast<time_t>(modTimes_[i]);
            rec.inode = inodes_[i];
            rec.devId = devIds_[i];
            func(i, rec, path);
        }
    }

    /// Batch callback for v5 serialization. Provides pathIdx and lower name data directly.
    /// Callback signature: void(uint32_t idx, const FileRecord& rec, uint32_t pathIdx,
    ///                          const char* lowerName, uint16_t lowerNameLen)
    template<typename Func>
    void forEachRecordInRangeV5(uint32_t startIdx, uint32_t count, Func&& func) const {
        std::shared_lock lock(mutex_);
        uint32_t end = std::min(startIdx + count, static_cast<uint32_t>(types_.size()));
        for (uint32_t i = startIdx; i < end; i++) {
            FileRecord rec;
            rec.name = origNamePool_.str(i);
            rec.type = types_[i];
            rec.size = sizes_[i];
            rec.modTime = static_cast<time_t>(modTimes_[i]);
            rec.inode = inodes_[i];
            rec.devId = devIds_[i];
            func(i, rec, pathIndices_[i],
                 namePool_.data(i), namePool_.length(i));
        }
    }

    /// Thread-safe copy of pathPool_ for serialization.
    StringPool pathPoolSnapshot() const {
        std::shared_lock lock(mutex_);
        return pathPool_;
    }

    /// Thread-safe snapshot of PathTable. Reconstructs from pathPool_ for compatibility.
    PathTable pathTableSnapshot() const {
        std::shared_lock lock(mutex_);
        PathTable pt;
        for (uint32_t i = 0; i < pathPool_.entryCount(); i++) {
            if (pathPool_.isLive(i)) {
                pt.intern(pathPool_.str(i));
            }
        }
        return pt;
    }

private:
    SearchEngineOptions options_;

    StringPool origNamePool_;              // contiguous original-case filenames (for v6 persistence)
    StringPool namePool_;                  // contiguous lowercase filenames
    StringPool pinyinInitialsPool_;        // per-record Chinese pinyin initials search keys
    std::vector<uint32_t> pathIndices_;    // per-record index into pathPool_
    StringPool pathPool_;                  // contiguous directory paths (deduplicated)

    // SoA columnar arrays — the canonical per-record storage
    std::vector<uint8_t>  types_;          // 1=file, 2=directory, 0=tombstone
    std::vector<uint64_t> sizes_;          // file size in bytes
    std::vector<int64_t>  modTimes_;       // modification time (Unix epoch)
    std::vector<uint64_t> inodes_;         // inode number
    std::vector<int32_t>  devIds_;         // device ID
    std::unordered_map<std::string, uint32_t> pathLookup_; // path string -> pathPool_ index
    std::unordered_map<std::string, uint32_t> lowerPathLookup_; // lowered path -> pathPool_ index
    std::unordered_map<uint64_t, uint32_t> pathIndex_; // hash(lower fullPath) -> record index
    std::unordered_map<uint64_t, std::vector<uint32_t>> pathIndexCollisions_; // rare hash collision overflow
    std::atomic<uint32_t> liveCount_{0};
    mutable std::shared_mutex mutex_;

    // Trigram inverted index for fast filename search
    std::unordered_map<Trigram, std::vector<uint32_t>> nameTrigramIndex_; // trigram -> record indices
    std::unordered_map<Trigram, std::vector<uint32_t>> pinyinInitialsTrigramIndex_; // trigram -> record indices

    // Path trigram index: two-level lookup for fast path-only matching
    std::unordered_map<Trigram, std::vector<uint32_t>> pathTrigramIndex_; // trigram -> sorted pathIdx
    std::vector<std::vector<uint32_t>> pathIdxToRecords_; // pathIdx -> sorted record indices

    // Extension index: extension string -> sorted record indices (files only)
    std::unordered_map<std::string, std::vector<uint32_t>> extensionIndex_;

    // CJK character-level bigram index: packed codepoint pair -> sorted record indices
    std::unordered_map<uint64_t, std::vector<uint32_t>> cjkBigramIndex_;

    /// Intern a directory path into pathPool_. Returns pathPool_ index.
    /// Deduplicates via pathLookup_. Must be called under unique_lock.
    uint32_t internPath(const std::string& path);

    /// Tombstone a record at idx: clear SoA columns. Must be called under unique_lock.
    void tombstoneAt(uint32_t idx);

    /// Append a record to SoA columns. Must be called under unique_lock.
    bool filenameVisibleUnlocked(uint32_t index) const;
    std::vector<std::string> filenameRoots_;
    std::vector<std::string> filenameExcludedPaths_;
    bool filenameIncludesSystem_ = true;
    std::vector<std::string> filenameSystemAllowedPaths_;
    void pushRecord(FileRecord&& rec);
    uint32_t findIndexForLowerPathUnlocked(const std::string& lowerFullPath) const;
    void setPathIndexUnlocked(const std::string& lowerFullPath, uint32_t idx);
    void erasePathIndexUnlocked(const std::string& lowerFullPath);
    bool lowerFullPathMatchesRecordUnlocked(uint32_t idx, const std::string& lowerFullPath) const;
    static uint64_t hashLowerFullPath(std::string_view lowerFullPath);
    void appendPinyinInitialsForRecordUnlocked(uint32_t idx, const std::string& name);

    /// Unlocked variants — caller must hold unique_lock on mutex_.
    bool removeByPathUnlocked(const std::string& fullPath);
    void updateByPathUnlocked(const std::string& fullPath, FileRecord&& updated);
    bool updateRegularFileMetadataUnlocked(uint32_t index, const std::string& path,
                                           const FileRecord& updated);
    std::vector<uint32_t> queryAdvancedNode(std::unique_ptr<QueryNode> ast, uint32_t maxResults,
        bool useTrigram, QueryTimingInfo& timing, uint64_t myGen, const std::atomic<uint64_t>* genPtr,
        QueryCandidateScope* scope, const std::function<bool(uint32_t)>& acceptRecord,
        const std::string& input) const;
    std::vector<uint32_t> prefixRecordCandidatesUnlocked(const std::string& lowerPrefix) const;

    /// Build trigram index from namePool_ (called inside loadRecords/compactRecords under lock)
    void buildTrigramIndex();
    void buildPinyinInitialsPoolFromOrigNames();
    void buildPinyinInitialsIndex();
    void addPinyinInitialsForRecord(uint32_t idx);
    void removePinyinInitialsForRecord(uint32_t idx);
    /// Add trigrams for a single record to the index
    void addTrigramsForRecord(uint32_t idx, const char* data, uint16_t len);
    /// Remove trigrams for a single record from the index
    void removeTrigramsForRecord(uint32_t idx);
    /// Remove trigrams using explicit name data (for tombstoned records whose namePool_ entry is cleared)
    void removeTrigramsForRecord(uint32_t idx, const char* data, uint16_t len);

    /// Build extension index from namePool_ (maps extension -> sorted record indices)
    void buildExtensionIndex();
    /// Add a record to the extension index (sorted insert)
    void addExtensionForRecord(uint32_t idx);
    /// Remove a record from the extension index
    void removeExtensionForRecord(uint32_t idx);
    /// Remove an extension posting using snapshot data after the live pool entry was tombstoned.
    void removeExtensionForRecord(uint32_t idx, const char* nameData, uint16_t nameLen);

    /// Build path trigram index from pathPool_
    void buildPathTrigramIndex();
    /// Rebuild pathIdx -> record indices mapping
    void rebuildPathIdxToRecords();
    /// Add a record to pathIdxToRecords_ (sorted insert)
    void addPathTrigramsForRecord(uint32_t idx);
    /// Remove a record from pathIdxToRecords_ (sorted remove)
    void removePathTrigramsForRecord(uint32_t idx);
    /// Ensure pathTrigramIndex_ has entries for a given pathIdx (called when PathTable grows)
    void ensurePathTrigramsForPathIdx(uint32_t pathIdx);

    static bool globMatch(const std::string& pattern, const std::string& text);

public:
    /// Match result from search: (record index, composite score).
    /// Score encodes (lower = better):
    ///   bits 24-31: name miss count (query terms NOT found in filename)
    ///   bits 16-23: match quality sum (per-term: 0=exact,1=prefix,2=boundary,3=substr)
    ///   bits  0-15: path length (clamped to 65535)
    struct Match { uint32_t idx; uint32_t score; };

    static uint32_t encodeScore(uint8_t missCount, uint8_t qualitySum, uint32_t pathLen) {
        return (uint32_t(missCount) << 24) | (uint32_t(qualitySum) << 16)
             | std::min(pathLen, uint32_t(0xFFFF));
    }

private:
    static bool segmentTextMatches(std::string_view candidate,
                                   std::string_view needle,
                                   PathSegmentKind kind);
    static bool namePatternMatches(const ParsedQuery& pq,
                                   const char* nameData,
                                   uint16_t nameLen,
                                   uint8_t recType);

    /// Node-centric structured query: name trigram → name verify → path constraint verify.
    /// Handles SEGMENTS and DIR_EXACT modes.
    void queryStructured(const ParsedQuery& pq,
                         size_t totalSize, const QueryCancelCtx& cancel,
                         std::vector<Match>& merged) const;

    /// DIR_LIST mode: find matching directories, return their direct children.
    void queryDirList(const ParsedQuery& pq,
                      size_t totalSize, const QueryCancelCtx& cancel,
                      std::vector<Match>& merged) const;

public:
    /// Check if a directory path matches the path segment constraints.
    static bool pathSegmentsMatch(std::string_view dirPath,
                                  const std::vector<PathSegment>& segments);
private:

    /// Estimate trigram candidate count for a keyword (min posting list size).
    /// Returns SIZE_MAX if keyword is < 3 chars, 0 if any trigram not in index.
    size_t estimateTrigramCost(const std::string& keyword) const;

    /// Tree-walk from anchor directory down to target segment, collecting matches.
    void treeWalkDown(uint32_t dirIdx, const ParsedQuery& pq,
                      int fromSegIdx, int toSegIdx,
                      size_t totalSize, const QueryCancelCtx& cancel,
                      std::vector<Match>& merged) const;

    /// Anchor on namePattern: trigram intersect + path verify. Returns false to fall back.
    bool queryStructuredNameAnchor(const ParsedQuery& pq,
                                   size_t totalSize, const QueryCancelCtx& cancel,
                                   std::vector<Match>& merged) const;

    /// Anchor on path segment: trigram intersect + tree-walk. Returns false to fall back.
    bool queryStructuredPathAnchor(const ParsedQuery& pq,
                                   size_t anchorIdx,
                                   size_t totalSize, const QueryCancelCtx& cancel,
                                   std::vector<Match>& merged) const;

    std::vector<bool> dirtyPages_;                 // dirty page bitmap
    std::atomic<uint64_t> fullRewriteGeneration_{0};
    std::atomic<uint64_t> acknowledgedRewriteGeneration_{0};

    /// Mark the page containing the given record index as dirty. Must be called under lock.
    void markPageDirty(uint32_t recordIndex);

    /// Append a mutation to the WAL and force a base rewrite if persistence fails.
    void appendWALUnlocked(WALOp op, const std::string& fullPath,
                           const FileRecord& record = {});
    void markFullRewriteNeeded() {
        fullRewriteGeneration_.fetch_add(1, std::memory_order_release);
    }

    std::shared_ptr<IndexWAL> wal_;
    std::atomic<uint64_t> compactionGen_{0};
    /// Bumped on every record-set change, including ones that do not compact.
    /// Session cancellation generation is a different counter.
    std::atomic<uint64_t> mutationEpoch_{1};
    void noteIndexMutationUnlocked();

    /// Plain substring queries remembered so the next keystroke can rescan
    /// their full hit list. One slot; a newer eligible query replaces it.
    static constexpr size_t kNarrowCaptureLimit = 2000000;
    struct NarrowTerm {
        std::string text;
        bool caseSensitive = false;
    };
    struct NarrowKey {
        bool pinyin = false;
        std::vector<NarrowTerm> terms;
        bool narrowsFrom(const NarrowKey& previous) const;
    };
    bool plainSubstringKey(const std::string& input, NarrowKey& out) const;
    bool loadNarrowIds(const NarrowKey& key, std::vector<uint32_t>& ids, uint64_t& epoch) const;
    void storeNarrowIds(const NarrowKey& key, std::vector<uint32_t> ids, uint64_t epoch) const;
    mutable std::mutex narrowMutex_;
    mutable bool narrowValid_ = false;
    mutable uint64_t narrowEpoch_ = 0;
    mutable NarrowKey narrowKey_{};
    mutable std::vector<uint32_t> narrowIds_;

    // Phase 2 two-stage startup: trigram indices built in background
    std::atomic<bool> phase2Pending_{false};
    uint32_t phase2StartRecordCount_{0};

    // Per-session query generation for cancellation.
    // Key: sessionId (0 = no cancellation). Value: shared atomic counter.
    mutable std::unordered_map<uint64_t, std::shared_ptr<std::atomic<uint64_t>>> sessionGenerations_;
    mutable std::mutex sessionGenMutex_;  // protects sessionGenerations_ map only

    // Recent files cache: top-K records by modTime, maintained incrementally
    static constexpr uint32_t kRecentCacheSize = 200;
    struct RecentEntry {
        time_t modTime;
        uint32_t index;
        bool operator<(const RecentEntry& o) const {
            return modTime > o.modTime || (modTime == o.modTime && index > o.index);
        }
    };
    std::set<RecentEntry> recentCache_;
    void rebuildRecentCache();
    void addToRecentCache(uint32_t idx, time_t modTime);
    void removeFromRecentCache(uint32_t idx, time_t modTime);

    /// Compute match priority: 0=exact, 1=starts-with, 2=contains.
    static uint8_t namePriority(const char* nameData, uint16_t nameLen,
                                const char* keyData, size_t keyLen);

    /// Intersect posting lists from a trigram index for a given keyword.
    /// Returns sorted candidate indices, or empty if any trigram is missing.
    /// Sets allFound to false if any trigram is not in the index.
    static std::vector<uint32_t> intersectPostingLists(
        const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
        const std::string& keyword,
        bool& allFound);

    /// Intersect trigrams from multiple literal segments for complex glob pre-filtering.
    static std::vector<uint32_t> intersectPostingListsMulti(
        const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
        const std::vector<std::string>& segments,
        bool& allFound);

    /// Union posting lists across multiple atoms for regex pre-filtering.
    /// Each atom's trigrams are intersected internally, then results are unioned.
    /// Safe for both AND and OR semantics from FilteredRE2.
    static std::vector<uint32_t> unionPostingListsMulti(
        const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
        const std::vector<std::string>& segments);

    /// Build full path in a reusable buffer: path + '/' + name.
    /// Lowercases the path portion via SIMD. Returns the full path length.
    /// Buffer is resized if needed (with 2x growth).
    static size_t buildFullPathBuf(std::vector<char>& buf,
                                   const char* pathData, uint16_t pathLen,
                                   const char* nameData, uint16_t nameLen);

    /// Build trigram index from standalone data (no member access, used by COW compaction)
    static std::unordered_map<Trigram, std::vector<uint32_t>>
        buildTrigramIndexFromData(const std::vector<uint8_t>& types,
                                  const StringPool& namePool);

    static StringPool buildPinyinInitialsPoolFromData(const StringPool& origNamePool);

    /// Build extension index from standalone data (no member access, used by COW compaction)
    static std::unordered_map<std::string, std::vector<uint32_t>>
        buildExtensionIndexFromData(const std::vector<uint8_t>& types,
                                    const StringPool& namePool);

    /// CJK character-level bigram index helpers
    static bool isCJKCodepoint(uint32_t cp);
    static std::vector<uint64_t> extractCJKBigrams(const char* data, uint16_t len);
    void addCJKBigramsForRecord(uint32_t idx, const char* data, uint16_t len);
    void removeCJKBigramsForRecord(uint32_t idx, const char* data, uint16_t len);
    static std::unordered_map<uint64_t, std::vector<uint32_t>> buildCJKBigramIndexFromData(
        const std::vector<uint8_t>& types, const StringPool& namePool);

    /// Build path trigram index from pathPool (lowercases on-the-fly)
    static std::unordered_map<Trigram, std::vector<uint32_t>>
        buildPathTrigramIndexFromData(const StringPool& pathPool);

    /// Build pathIdx -> record indices mapping from standalone data (used by COW compaction)
    static std::vector<std::vector<uint32_t>>
        buildPathIdxToRecordsFromData(const std::vector<uint8_t>& types,
                                      const std::vector<uint32_t>& pathIndices,
                                      uint32_t pathPoolSize);

    /// Build recent cache from standalone data (no member access, used by COW compaction)
    static std::set<RecentEntry>
        buildRecentCacheFromData(const std::vector<uint8_t>& types,
                                 const std::vector<int64_t>& modTimes,
                                 uint32_t cacheSize);
};
