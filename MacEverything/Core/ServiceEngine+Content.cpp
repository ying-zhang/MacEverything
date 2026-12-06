#include "ServiceEngine.h"
#include "Logger.h"
#include <filesystem>
#include <dispatch/dispatch.h>
#include "PathUtils.h"

namespace fs = std::filesystem;

// ═══════════════════════════════════════════════════════
//  Content persistence setup
// ═══════════════════════════════════════════════════════

void ServiceEngine::setupContentPersistence() {
    auto cfg = safeConfig();
    if (!cfg.contentIndexingEnabled) return;

    auto contentIndex = safeContentIndex();
    auto engine = safeEngine();
    if (!contentIndex || !engine) return;

    std::string cacheDir = cfg.cachePath;
    fs::create_directories(cacheDir);

    std::string basePath = cacheDir + "/content_index.bin";
    std::string walPath  = cacheDir + "/content_index.wal";

    auto newContentPersistence = std::make_shared<ContentIndexPersistence>(
        contentIndex, basePath, walPath,
        [engine](const std::string& path) { return engine->indexForPath(path); });
    setContentPersistence(newContentPersistence);
    newContentPersistence->load();
    const auto overrideSize = contentMaxFileSizeOverride_.load(std::memory_order_acquire);
    if (overrideSize > 0) contentIndex->setMaxFileSize(overrideSize);

    newContentPersistence->attachWAL();
    const auto maxSize = contentIndex->getMaxFileSize();
    {
        std::lock_guard scopeLock(scopeMutationMutex_);
        if (safeConfig().contentIndexingEnabled) {
            for (const auto index : contentIndex->getIndexedFileIndices()) {
                const auto record = engine->getRecord(index);
                const auto path = contentIndex->indexedFilePath(index);
                if (record.type == 1 && record.size <= maxSize &&
                    !path.empty() && contentPathAllowed_(path)) continue;
                contentIndex->removeFile(index);
                if (!path.empty()) newContentPersistence->walAppendRemove(index, path);
            }
        }
    }
    if (cfg.automaticMaintenanceEnabled) {
        newContentPersistence->startAutoCompaction(300.0);
    }

    // Wire content persistence into IndexPersistence so fullCompact() can
    // flush content index after remapping file indices.
    auto persistence = safePersistence();
    if (persistence) {
        persistence->setContentIndexPersistence(newContentPersistence);
    }
}

// ═══════════════════════════════════════════════════════
//  Content indexing (parallel via dispatch_apply)
// ═══════════════════════════════════════════════════════

void ServiceEngine::setContentMaxFileSize(uint64_t bytes) {
    const auto previous = contentMaxFileSizeOverride_.exchange(bytes, std::memory_order_acq_rel);
    auto index = safeContentIndex();
    if (!index) return;
    index->setMaxFileSize(bytes);
    if (auto persistence = safeContentPersistence()) persistence->saveConfiguration();
    if (previous != bytes && startupCompleted_.load(std::memory_order_acquire) &&
        safeConfig().contentIndexingEnabled) {
        requestContentIndexRebuild(index->getExtensions(), bytes);
    }
}

void ServiceEngine::startContentIndexing() {
    if (!safeConfig().contentIndexingEnabled) return;

    auto engine = safeEngine();
    auto contentIndex = safeContentIndex();
    if (!engine || !contentIndex) return;

    isContentIndexing_.store(true, std::memory_order_relaxed);
    cancelContentIndexing_.store(false, std::memory_order_relaxed);
    uint64_t myGeneration = contentIndexGeneration_.load(std::memory_order_acquire);
    contentIndexingActiveGeneration_.store(myGeneration, std::memory_order_release);
    uint64_t lifecycleGeneration = lifecycleGeneration_.load(std::memory_order_acquire);

    LOG_INFO("ServiceEngine", "Content indexing started");

    auto contentPersistence = safeContentPersistence();

    dispatch_group_enter(contentIndexingGroup_);
    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!this->isGenerationCurrent(lifecycleGeneration)) {
            if (this->contentIndexingActiveGeneration_.load(std::memory_order_acquire) == myGeneration) {
                this->isContentIndexing_.store(false, std::memory_order_release);
            }
            dispatch_group_leave(this->contentIndexingGroup_);
            return;
        }
        auto contentStart = std::chrono::steady_clock::now();

        // Build a lightweight list of all eligible files. indexFile() uses modTime
        // to skip unchanged content, while visiting every record discovers files
        // created while the app was offline or after a journal truncation.
        struct FileEntry { std::string fullPath; };
        auto fileEntries = std::make_shared<std::vector<FileEntry>>();
        {
            uint32_t total = engine->recordCount();
            std::vector<uint32_t> allIndices;
            allIndices.reserve(total);
            for (uint32_t i = 0; i < total; i++) allIndices.push_back(i);

            fileEntries->reserve(total);
            engine->forEachRecordWithPath(allIndices, [&](uint32_t, const FileRecord& r, const std::string& path) {
                if (r.type != 1) return;
                auto fullPath = SearchEngine::makeFullPath(path, r.name);
                if (!this->isPathAllowedByConfig(fullPath, true)) return;
                fileEntries->push_back({std::move(fullPath)});
            });
            LOG_INFO("ServiceEngine", "Content indexing: reconciling "
                     << fileEntries->size() << " regular files");
        }

        uint32_t total = static_cast<uint32_t>(fileEntries->size());
        auto indexed = std::make_shared<std::atomic<uint32_t>>(0);
        auto skipped = std::make_shared<std::atomic<uint32_t>>(0);
        auto lastReported = std::make_shared<std::atomic<uint32_t>>(0);

        dispatch_queue_t concurrentQ = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
        bool hasNetworkRoot = false;
        auto contentConfig = this->safeConfig();
        std::vector<std::string> contentRoots = contentConfig.contentRoots;
        if (contentRoots.empty() && contentConfig.contentRootsUseMainIndex) {
            contentRoots = contentConfig.scanRoots;
            if (contentRoots.empty()) contentRoots.push_back(contentConfig.scanRoot);
        }
        for (const auto& root : contentRoots) {
            if (PathUtils::isNetworkFilesystem(root)) {
                hasNetworkRoot = true;
                break;
            }
        }
        // Reading, Unicode normalization and trigram extraction hold several
        // representations of a file. Bound local as well as network readers;
        // the 10/20 MB settings use one worker to avoid multiplying that peak.
        const long readerCount = contentIndex->getMaxFileSize() > 5 * 1024 * 1024 ? 1 : 4;
        dispatch_semaphore_t indexingSlots = dispatch_semaphore_create(readerCount);
        LOG_INFO("ServiceEngine", "Content indexing: max " << readerCount
                 << " concurrent readers" << (hasNetworkRoot ? " (network volume)" : ""));
        const auto& entries = *fileEntries;

        dispatch_apply(total, concurrentQ, ^(size_t i) {
            if (indexingSlots) dispatch_semaphore_wait(indexingSlots, DISPATCH_TIME_FOREVER);
            auto releaseIndexingSlot = [&] {
                if (indexingSlots) dispatch_semaphore_signal(indexingSlots);
            };
            if (this->shuttingDown_.load(std::memory_order_relaxed)) {
                releaseIndexingSlot();
                return;
            }
            if (this->cancelContentIndexing_.load(std::memory_order_relaxed) ||
                !this->safeConfig().contentIndexingEnabled) {
                releaseIndexingSlot();
                return;
            }
            if (this->contentIndexGeneration_.load(std::memory_order_acquire) != myGeneration) {
                releaseIndexingSlot();
                return;
            }

            const auto& entry = entries[i];
            if (!this->isPathAllowedByConfig(entry.fullPath, true)) {
                releaseIndexingSlot();
                return;
            }
            if (this->isVolumeUnmounting(entry.fullPath)) {
                releaseIndexingSlot();
                return;
            }
            auto mappingLease = contentIndex->acquireFileIndexMappingLease();
            uint32_t fileIndex = engine->indexForPath(entry.fullPath);
            if (fileIndex == UINT32_MAX) {
                releaseIndexingSlot();
                return;
            }
            time_t modTime = 0;
            engine->forEachRecordWithPath({fileIndex},
                [&](uint32_t, const FileRecord& record, const std::string&) {
                    modTime = record.modTime;
                });
            auto update = contentIndex->indexFile(fileIndex, entry.fullPath, modTime);

            if (update != ContentIndexUpdate::Unchanged && contentPersistence) {
                contentPersistence->walAppendCurrentFile(fileIndex, entry.fullPath);
            } else if (update == ContentIndexUpdate::Unchanged && contentIndex->isFileIndexed(fileIndex)) {
                skipped->fetch_add(1, std::memory_order_relaxed);
            }

            uint32_t current = indexed->fetch_add(1, std::memory_order_relaxed) + 1;

            // Report progress every 500 files
            if (current - lastReported->load(std::memory_order_relaxed) >= 500) {
                lastReported->store(current, std::memory_order_relaxed);
                if (this->onContentIndexProgress) {
                    this->onContentIndexProgress(current, total);
                }
            }
            releaseIndexingSlot();
        });
        if (indexingSlots) dispatch_release(indexingSlots);

        auto contentElapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - contentStart).count();
        uint32_t totalIndexed = contentIndex->indexedFileCount();
        uint32_t skippedCount = skipped->load(std::memory_order_relaxed);
        LOG_INFO("ServiceEngine", "Content indexing completed: "
                 << totalIndexed << " files (" << skippedCount
                 << " skipped by modTime) in " << contentElapsed << "s");

        if (this->contentIndexingActiveGeneration_.load(std::memory_order_acquire) == myGeneration) {
            this->isContentIndexing_.store(false, std::memory_order_release);
        }

        if (this->contentIndexGeneration_.load(std::memory_order_acquire) == myGeneration &&
            this->safeConfig().contentIndexingEnabled && this->onContentIndexComplete) {
            this->onContentIndexComplete(totalIndexed);
        }
        dispatch_group_leave(this->contentIndexingGroup_);
    });
}

// ═══════════════════════════════════════════════════════
//  Rebuild content index (cancel in-flight, clear, re-index)
// ═══════════════════════════════════════════════════════

void ServiceEngine::rebuildContentIndex() {
    contentRebuildRevision_.fetch_add(1, std::memory_order_acq_rel);
    auto work = ^{
        std::vector<std::string> extensions;
        uint64_t maxFileSize = 0;
        bool consumedPendingConfig = false;
        {
            std::lock_guard<std::mutex> lock(this->contentRebuildRequestMutex_);
            if (this->hasPendingContentConfig_) {
                extensions = this->pendingContentExtensions_;
                maxFileSize = this->pendingContentMaxFileSize_;
                this->hasPendingContentConfig_ = false;
                consumedPendingConfig = true;
            }
        }
        if (!consumedPendingConfig) {
            auto contentIndex = this->safeContentIndex();
            if (!contentIndex) return;
            extensions = contentIndex->getExtensions();
            maxFileSize = contentIndex->getMaxFileSize();
        }
        this->rebuildContentIndexOnMutationQueue(extensions, maxFileSize);
    };
    if (dispatch_get_specific(this) == this) work();
    else dispatch_sync(mutationQueue_, work);
}

void ServiceEngine::rebuildContentIndex(const std::vector<std::string>& extensions,
                                        uint64_t maxFileSize) {
    {
        std::lock_guard<std::mutex> lock(contentRebuildRequestMutex_);
        pendingContentExtensions_ = extensions;
        pendingContentMaxFileSize_ = maxFileSize;
        hasPendingContentConfig_ = true;
    }
    contentRebuildRevision_.fetch_add(1, std::memory_order_acq_rel);
    auto work = ^{ this->rebuildContentIndex(); };
    if (dispatch_get_specific(this) == this) work();
    else dispatch_sync(mutationQueue_, work);
}

void ServiceEngine::requestContentIndexRebuild(
    const std::vector<std::string>& extensions, uint64_t maxFileSize) {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lock(contentRebuildRequestMutex_);
        pendingContentExtensions_ = extensions;
        pendingContentMaxFileSize_ = maxFileSize;
        hasPendingContentConfig_ = true;
    }
    const uint64_t revision = contentRebuildRevision_.fetch_add(1, std::memory_order_acq_rel) + 1;
    dispatch_async(mutationQueue_, ^{
        if (revision != this->contentRebuildRevision_.load(std::memory_order_acquire)) return;
        std::vector<std::string> desiredExtensions;
        uint64_t desiredMaxFileSize = 0;
        {
            std::lock_guard<std::mutex> lock(this->contentRebuildRequestMutex_);
            if (!this->hasPendingContentConfig_) return;
            desiredExtensions = this->pendingContentExtensions_;
            desiredMaxFileSize = this->pendingContentMaxFileSize_;
            this->hasPendingContentConfig_ = false;
        }
        this->rebuildContentIndexOnMutationQueue(desiredExtensions, desiredMaxFileSize);
    });
}

void ServiceEngine::rebuildContentIndexOnMutationQueue(
    const std::vector<std::string>& extensions, uint64_t maxFileSize) {
    if (!ensureInstanceLock(safeConfig())) return;
    auto contentIndex = safeContentIndex();
    if (!contentIndex) return;
    contentMaxFileSizeOverride_.store(maxFileSize, std::memory_order_release);
    const auto cachePath = safeConfig().cachePath;
    fs::create_directories(cachePath);
    auto configOnly = std::make_shared<ContentIndex>();
    configOnly->setExtensions(extensions);
    configOnly->setMaxFileSize(maxFileSize);
    ContentIndexPersistence configuration(configOnly, cachePath + "/content_index.bin", cachePath + "/content_index.wal");
    if (!configuration.saveConfiguration()) {
        LOG_ERROR("ServiceEngine", "Failed to persist content configuration");
    }
    if (!safeConfig().contentIndexingEnabled) {
        contentIndex->setExtensions(extensions);
        contentIndex->setMaxFileSize(maxFileSize);
        return;
    }

    auto engine = safeEngine();
    if (!engine) return;

    // Cancel in-flight content indexing and wait
    contentIndexGeneration_.fetch_add(1, std::memory_order_acq_rel);
    if (isContentIndexing_.load(std::memory_order_relaxed)) {
        cancelContentIndexing_.store(true, std::memory_order_relaxed);
        dispatch_group_wait(contentIndexingGroup_, DISPATCH_TIME_FOREVER);
    }

    // Detach from the main persistence object first. Its compaction mutex waits
    // for a synchronous content compact already in progress and prevents new
    // ones from retaining the old persistence object.
    auto persistence = safePersistence();
    if (persistence) {
        persistence->setContentIndexPersistence(nullptr);
        persistence->setContentIndex(nullptr);
    }

    // Stop old content persistence
    {
        auto oldCP = safeContentPersistence();
        if (oldCP) {
            oldCP->stopAutoCompactionAndWait();
        }
        setContentPersistence(nullptr);
    }

    // Replace contentIndex under exclusive lock
    {
        auto newIndex = std::make_shared<ContentIndex>();
        newIndex->setExtensions(extensions);
        newIndex->setMaxFileSize(maxFileSize);

        std::unique_lock lock(contentMutex_);
        contentIndex_ = newIndex;
    }
    if (persistence) persistence->setContentIndex(safeContentIndex());

    // A configuration rebuild must not reload entries for extensions or file
    // sizes that are no longer allowed.
    std::string cacheDir = safeConfig().cachePath;
    std::error_code ec;
    fs::remove(cacheDir + "/content_index.bin", ec);
    ec.clear();
    fs::remove(cacheDir + "/content_index.wal", ec);
    ec.clear();
    for (const auto& entry : fs::directory_iterator(cacheDir, ec)) {
        if (ec) break;
        if (entry.path().filename().string().rfind("content_index.wal.seg.", 0) == 0) {
            fs::remove(entry.path(), ec);
            ec.clear();
        }
    }

    // Re-setup persistence and re-index. Content-only roots need their own
    // metadata scan when they were absent from a previously loaded cache.
    setupContentPersistence();
    const auto cfg = safeConfig();
    for (const auto& root : cfg.contentRoots) rescanSubtree(root);
    startContentIndexing();
}

void ServiceEngine::clearContentIndex() {
    contentRebuildRevision_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(contentRebuildRequestMutex_);
        hasPendingContentConfig_ = false;
    }
    auto work = ^{ this->clearContentIndexOnMutationQueue(); };
    if (dispatch_get_specific(this) == this) work();
    else dispatch_sync(mutationQueue_, work);
}

void ServiceEngine::clearContentIndexOnMutationQueue() {
    if (!ensureInstanceLock(safeConfig())) return;
    auto contentIndex = safeContentIndex();
    if (!contentIndex) return;

    contentIndexGeneration_.fetch_add(1, std::memory_order_acq_rel);
    if (isContentIndexing_.load(std::memory_order_relaxed)) {
        cancelContentIndexing_.store(true, std::memory_order_relaxed);
        dispatch_group_wait(contentIndexingGroup_, DISPATCH_TIME_FOREVER);
    }

    std::vector<std::string> exts = contentIndex->getExtensions();
    uint64_t maxSize = contentIndex->getMaxFileSize();

    auto persistence = safePersistence();
    if (persistence) {
        persistence->setContentIndexPersistence(nullptr);
        persistence->setContentIndex(nullptr);
    }

    {
        auto oldCP = safeContentPersistence();
        if (oldCP) {
            oldCP->stopAutoCompactionAndWait();
        }
        setContentPersistence(nullptr);
    }

    std::string cacheDir = safeConfig().cachePath;
    std::error_code ec;
    fs::remove(cacheDir + "/content_index.bin", ec);
    ec.clear();
    fs::remove(cacheDir + "/content_index.wal", ec);
    ec.clear();
    for (const auto& entry : fs::directory_iterator(cacheDir, ec)) {
        if (ec) break;
        if (entry.path().filename().string().rfind("content_index.wal.seg.", 0) == 0) {
            fs::remove(entry.path(), ec);
            ec.clear();
        }
    }

    auto newIndex = std::make_shared<ContentIndex>();
    newIndex->setExtensions(exts);
    newIndex->setMaxFileSize(maxSize);

    {
        std::unique_lock lock(contentMutex_);
        contentIndex_ = newIndex;
    }
    if (persistence) persistence->setContentIndex(newIndex);

    if (safeConfig().contentIndexingEnabled) {
        setupContentPersistence();
    }

    isContentIndexing_.store(false, std::memory_order_relaxed);
    cancelContentIndexing_.store(false, std::memory_order_relaxed);

    if (onContentIndexComplete) {
        onContentIndexComplete(0);
    }
}

// ═══════════════════════════════════════════════════════
//  Per-file content update (called from FSEvents path)
// ═══════════════════════════════════════════════════════

void ServiceEngine::updateContentForPath(
    const std::string& fullPath, bool removed,
    std::shared_ptr<SearchEngine> engine, const timespec* observedChangeTime, bool forceRead)
{
    if (!safeConfig().contentIndexingEnabled) return;
    if (!removed && !isPathAllowedByConfig(fullPath, true)) return;
    if (!removed && isVolumeUnmounting(fullPath)) return;

    auto contentIndex = safeContentIndex();
    if (!engine || !contentIndex) return;

    auto contentPersistence = safeContentPersistence();
    if (removed) {
        // The event batch holds the exclusive mapping lock until metadata is updated.
        uint32_t fileIndex = engine->indexForPath(fullPath);
        if (fileIndex != UINT32_MAX && contentIndex->isFileIndexed(fileIndex)) {
            contentIndex->removeFile(fileIndex);
            if (contentPersistence) {
                contentPersistence->walAppendRemove(fileIndex, fullPath);
            }
        }
    } else {
        auto mappingLease = contentIndex->acquireFileIndexMappingLease();
        uint32_t fileIndex = engine->indexForPath(fullPath);
        if (fileIndex != UINT32_MAX) {
            time_t modTime = 0;
            engine->forEachRecordWithPath({fileIndex}, [&](uint32_t, const FileRecord& r, const std::string&) {
                modTime = r.modTime;
            });
            auto update = contentIndex->indexFile(fileIndex, fullPath, modTime, observedChangeTime, forceRead);
            if (update != ContentIndexUpdate::Unchanged && contentPersistence) {
                contentPersistence->walAppendCurrentFile(fileIndex, fullPath);
            }
        }
    }
}
