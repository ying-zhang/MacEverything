#pragma once
#include "FileRecord.h"
#include <vector>
#include <queue>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <string>
#include <functional>

namespace PathUtils {
struct VolumeKindStore;
}

struct ScanConfig {
    std::vector<std::string> excludedPaths;
    std::vector<std::string> excludedPatterns;
    std::vector<std::string> systemAllowedPaths;
    std::function<bool(const std::string&)> pathAllowed;
    std::vector<std::string> optionalRoots;
    bool skipOnlyMissingOptionalRoots = false;
    bool collectChangeTime = false;
    bool includeHidden = false;
    bool includeSystem = false;
    bool includeAppBundleContents = false;
    /// When null, classification uses the process-wide store. ServiceEngine
    /// passes its own store so two caches cannot overwrite each other.
    PathUtils::VolumeKindStore* volumeKinds = nullptr;
};

struct InodeKey {
    dev_t dev;
    uint64_t ino;
    bool operator==(const InodeKey& other) const {
        return dev == other.dev && ino == other.ino;
    }
};

struct InodeKeyHash {
    size_t operator()(const InodeKey& k) const {
        size_t h1 = std::hash<int32_t>{}(k.dev);
        size_t h2 = std::hash<uint64_t>{}(k.ino);
        return h1 ^ (h2 * 0x9e3779b97f4a7c15ULL + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
    }
};

class DirectoryScanner {
public:
    struct Stats {
        std::atomic<uint64_t> fileCount{0};
        std::atomic<uint64_t> dirCount{0};
        std::atomic<uint64_t> symlinkCount{0};
        std::atomic<uint64_t> otherCount{0};
        std::atomic<uint64_t> errorCount{0};
    };

    void scan(const std::string& rootPath);
    void scan(const std::vector<std::string>& rootPaths, const ScanConfig& config = {});
    void cancel() {
        cancelled_.store(true, std::memory_order_relaxed);
        queueCV_.notify_all();
    }
    bool isCancelled() const { return cancelled_.load(std::memory_order_relaxed); }
    // A complete scan has no missing required roots, aside from tracked
    // unplugged local disks. Callers replacing a cache can separately check
    // whether any optional roots were deferred.
    bool isComplete() const {
        return !cancelled_.load(std::memory_order_relaxed) &&
               rootFailureCount_.load(std::memory_order_acquire) == 0;
    }
    uint32_t deferredVolumeCount() const {
        return deferredVolumeCount_.load(std::memory_order_acquire);
    }
    uint32_t reachableRootCount() const {
        return reachableRootCount_.load(std::memory_order_acquire);
    }
    size_t unavailableOptionalRootCount() const { return unavailableOptionalRoots_.size(); }
    const std::vector<std::string>& unavailableOptionalRoots() const { return unavailableOptionalRoots_; }
    const std::vector<std::string>& deferredVolumeRoots() const { return deferredVolumeRoots_; }
    const Stats& getStats() const { return stats_; }

    // Move all per-thread results into a single flat vector. Call after scan completes.
    std::vector<FileRecord> takeResults();

private:
    struct WorkItem {
        std::string path;
        dev_t rootDev;
    };
    std::queue<WorkItem> workQueue_;
    std::mutex queueMutex_;
    std::condition_variable queueCV_;
    std::atomic<int> activeTasks_{0};
    std::atomic<bool> done_{false};
    std::atomic<bool> cancelled_{false};
    std::atomic<uint32_t> rootFailureCount_{0};
    std::vector<std::string> unavailableOptionalRoots_;
    std::vector<std::string> deferredVolumeRoots_;
    std::atomic<uint32_t> deferredVolumeCount_{0};
    std::atomic<uint32_t> reachableRootCount_{0};

    std::unordered_set<InodeKey, InodeKeyHash> visitedDirs_;
    std::mutex dedupMutex_;
    ScanConfig config_;

    std::vector<std::vector<FileRecord>> threadResults_;
    Stats stats_;

    void workerThread(int threadIndex);
    void scanDirectory(const std::string& dirPath, dev_t rootDev,
                       char* buffer, int threadIndex);
    void scanDirectoryWithReaddir(const std::string& dirPath, dev_t rootDev,
                                  int threadIndex);
    bool tryVisitDirectory(dev_t dev, uint64_t ino);
    bool shouldExclude(const std::string& fullPath, const std::string& name, bool isDirectory) const;
};
