#pragma once
#include "PathUtils.h"
#include <CoreFoundation/CoreFoundation.h>
#include <chrono>
#include <iterator>
#include <limits>
#include <sys/mount.h>

static bool waitForMainFlag(const std::atomic<bool>& flag, double seconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!flag.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
    }
    return true;
}

static bool engineHasFileName(ServiceEngine& service, const std::string& query,
                              const std::string& name) {
    auto engine = service.safeEngine();
    if (!engine) return false;
    for (uint32_t idx : engine->query(query, 20)) {
        if (engine->getRecord(idx).name == name) return true;
    }
    return false;
}

static bool startReviewService(ServiceEngine& service) {
    auto completed = std::make_shared<std::atomic<bool>>(false);
    service.startFullScan([completed](uint32_t, bool) {
        completed->store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        if (completed->load(std::memory_order_acquire) && service.startupCompletedForTests() &&
            service.deferredDrainCountForTests() > 0) return true;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    }
    return false;
}

static bool drainReviewMutations(ServiceEngine& service, const fs::path& root) {
    auto drained = std::make_shared<std::atomic<bool>>(false);
    service.removeSubtree((root / "zz-review-mutation-barrier").string(), [drained](uint32_t) {
        drained->store(true, std::memory_order_release);
    });
    return waitForMainFlag(*drained, 20);
}

static void writeVolumeKindFile(const fs::path& file, const std::string& kind,
                                const std::string& uuid, const std::string& indexedUuid,
                                const std::string& volumePath) {
    std::ofstream out(file);
    out << "v2\n" << kind
        << ' ' << uuid.size() << ' ' << uuid
        << ' ' << indexedUuid.size() << ' ' << indexedUuid
        << ' ' << volumePath.size() << ' ' << volumePath << '\n';
}

static void runReviewRegressionTests() {
    std::cout << "\n=== Part 78: Review Regression Tests ===\n";

    {
        SearchEngine engine;
        engine.loadRecords({
            {"report[1].txt", "/names/archive", 1, 10, 1},
            {"other.txt", "/names/report[1]", 1, 10, 1},
            {"report1.txt", "/names/archive", 1, 10, 1},
            {"report[1].txt", "/content", 1, 10, 1},
            {"say \"yes\".txt", "/names/archive", 1, 10, 1},
            {"cafe\xcc\x81.txt", "/names/archive", 1, 10, 1},
            {"Straße.txt", "/names/archive", 1, 10, 1},
            {"ﬁ.txt", "/names/archive", 1, 10, 1},
            {"İ.txt", "/names/archive", 1, 10, 1}
        });
        engine.setFilenameScope({"/names"}, {});
        auto literal = engine.queryLiteralFilename("report[1]", "ext:txt", "", 10);
        check(literal.size() == 1 && engine.getRecord(literal.front()).path == "/names/archive",
              "Review: combined search filename matching is literal and respects filename scope");
        check(engine.queryLiteralFilename("report[1]", "ext:md", "", 10).empty(),
              "Review: combined search filename matching honors metadata filters");
        check(engine.queryLiteralFilename("txt", "", "/names/report[1]", 1).size() == 1,
              "Review: combined search applies path filters before the result limit");
        check(engine.queryLiteralFilename("say \"yes\"", "", "", 10).size() == 1,
              "Review: combined search handles quotes and whitespace literally");
        check(engine.queryLiteralFilename("café", "", "", 10).size() == 1,
              "Review: combined search filename matching supports canonical Unicode equivalents");
        const auto generation = engine.compactionGeneration();
        for (const auto& [keyword, name] :
             {std::pair{"STRASSE", "Straße.txt"}, {"fi", "ﬁ.txt"}, {"i\xcc\x87", "İ.txt"}}) {
            const auto matches = engine.queryLiteralFilename(keyword, "ext:txt", "", 10);
            const auto id = engine.indexForPath(std::string("/names/archive/") + name);
            check(matches.size() == 1 && matches.front() == id &&
                  engine.matchesFilename(id, generation, SearchEngine::makeLiteralFilenameMatcher(keyword)),
                  "Review: filename-only and joint matching use the same complete Unicode folds");
        }
        const auto dotted = engine.indexForPath("/names/archive/İ.txt");
        const auto plainI = engine.queryLiteralFilename("i", "", "", 10);
        check(std::find(plainI.begin(), plainI.end(), dotted) == plainI.end() &&
              !engine.matchesFilename(dotted, generation, SearchEngine::makeLiteralFilenameMatcher("i")),
              "Review: a partial Unicode fold cannot establish a filename hit");
        std::atomic<uint64_t> cancelled{2};
        check(engine.queryLiteralFilename("txt", "", "", 10, 1, &cancelled).empty(),
              "Review: combined filename branch shares content query cancellation");
    }

    // Network polling uses subtree rescans even when no file changed. Such
    // scans must preserve IDs and content, including while content indexing is
    // still catching up. The same path is exercised locally for deterministic CI.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_content_reconcile_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto subtree = root / "collection";
        const auto sibling = root / "neighbor";
        fs::remove_all(cache);
        fs::create_directories(subtree);
        fs::create_directories(sibling);
        for (int i = 0; i < 64; ++i) {
            std::ofstream(subtree / ("sample-" + std::to_string(i) + ".txt")) << "stablemarker original text";
        }
        std::ofstream(sibling / "outside.txt") << "outsidecontentmarker";
        ServiceConfig config;
        config.scanRoots = {root.string()};
        config.cachePath = (cache / "index").string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = true;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        std::atomic<bool> contentReady{false};
        service.onContentIndexComplete = [&](uint32_t) { contentReady = true; };
        const bool ready = startReviewService(service);
        auto content = service.safeContentIndex();
        auto engine = service.safeEngine();
        auto waitCount = [&](uint32_t expected) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                if (content && content->indexedFileCount() == expected && contentReady.load()) return true;
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
            }
            return false;
        };
        auto rescan = [&] {
            std::atomic<bool> done{false};
            service.rescanSubtree(subtree.string(), [&] { done = true; });
            return waitForMainFlag(done, 10);
        };
        check(ready && waitCount(65), "Review: content reconciliation fixture indexes all text files");
        const auto sample = (subtree / "sample-0.txt").string();
        const uint32_t stableIndex = engine->indexForPath(sample);
        const uint32_t recordCount = engine->recordCount();
        const auto mappingGeneration = content->mappingGeneration();
        const auto contentWal = service.safeContentPersistence()->walPath();
        const auto walSize = fs::file_size(contentWal);
        bool noOpScans = true;
        for (int i = 0; i < 3; ++i) {
            noOpScans = rescan() && engine->indexForPath(sample) == stableIndex &&
                engine->recordCount() == recordCount && content->indexedFileCount() == 65 &&
                content->mappingGeneration() == mappingGeneration && noOpScans;
        }
        check(noOpScans, "Review: repeated unchanged rescans preserve content, record IDs and mapping generation");
        check(fs::file_size(contentWal) == walSize, "Review: unchanged rescans do not rewrite the content WAL");
        check(engine->indexForPath(subtree.string()) != UINT32_MAX,
              "Review: incremental reconciliation retains the subtree root record");

        ContentFileInfo originalInfo;
        check(content->getFileInfo(stableIndex, originalInfo), "Review: failed read fixture has original postings");
        std::ofstream(sample, std::ios::app) << " transientrecoverymarker";
        content->setFileReaderForTests([](char* data, size_t size, FILE* handle) {
            return fread(data, 1, size / 2, handle);
        });
        service.queueWatcherEventsForTests({{sample, kFSEventStreamEventFlagItemModified}});
        ContentFileInfo afterFailure;
        check(drainReviewMutations(service, root) && engine->indexForPath(sample) == stableIndex &&
              content->getFileInfo(stableIndex, afterFailure) &&
              afterFailure.contentHash == originalInfo.contentHash && afterFailure.needsRead,
              "Review: file events preserve prior content and mark short reads for retry");
        const auto retryWalSize = fs::file_size(contentWal);
        const auto retryEntries = ContentIndexWAL::readAll(contentWal);
        check(retryWalSize > walSize && !retryEntries.empty() &&
              retryEntries.back().op == ContentIndexWAL::Entry::Add &&
              retryEntries.back().fullPath == sample && retryEntries.back().lastModTime == 0 &&
              retryEntries.back().contentHash == originalInfo.contentHash,
              "Review: the WAL records the retry alongside the prior content postings");
        auto replayed = std::make_shared<ContentIndex>();
        ContentIndexPersistence replay(replayed, contentWal + ".no-base", contentWal);
        const auto allow = [](uint32_t, std::string&) { return true; };
        check(replay.load() &&
              replayed->indexFile(stableIndex, sample, originalInfo.lastModTime) == ContentIndexUpdate::Upserted &&
              replayed->query("transientrecoverymarker", 1, allow).size() == 1,
              "Review: WAL replay retries content even without a newer timestamp observation");
        std::ofstream(sample, std::ios::app) << " anotherchange";
        content->setFileReaderForTests([](char*, size_t, FILE*) -> size_t {
            errno = EIO;
            return 0;
        });
        check(rescan() && engine->indexForPath(sample) == stableIndex &&
              content->getFileInfo(stableIndex, afterFailure) && afterFailure.contentHash == originalInfo.contentHash &&
              fs::file_size(contentWal) == retryWalSize,
              "Review: a repeated I/O failure preserves prior content without duplicating the retry record");
        content->setFileReaderForTests(nullptr);
        check(rescan() && content->query("transientrecoverymarker", 1,
              [](uint32_t, std::string&) { return true; }).size() == 1,
              "Review: a later complete rescan makes new contents searchable");

        // A size change must refresh content even if the timestamp is preserved.
        const auto changed = subtree / "sample-1.txt";
        const auto oldTime = fs::last_write_time(changed);
        std::ofstream(changed) << "replacementcontentmarker with a different byte length";
        fs::last_write_time(changed, oldTime);
        fs::remove(subtree / "sample-2.txt");
        std::ofstream(subtree / "arrived.txt") << "arrivedcontentmarker";
        check(rescan() && content->indexedFileCount() == 65,
              "Review: reconciliation applies add/update/delete without clearing unchanged content");
        check(engine->indexForPath(sample) == stableIndex && content->isFileIndexed(stableIndex),
              "Review: changing neighboring files preserves unchanged content IDs");
        auto query = [&](const std::string& keyword) {
            return content->query(keyword, 10, [](uint32_t, std::string& path) { return !path.empty(); });
        };
        check(query("replacementcontentmarker").size() == 1 && query("arrivedcontentmarker").size() == 1,
              "Review: new and changed text is searchable after reconciliation");
        check(query("outsidecontentmarker").size() == 1,
              "Review: subtree reconciliation preserves content outside its prefix");
        check(engine->indexForPath((subtree / "sample-2.txt").string()) == UINT32_MAX,
              "Review: reconciliation removes truly deleted files");

        const auto original = fs::last_write_time(sample);
        std::ofstream(sample) << "updatedtoken original text";
        fs::last_write_time(sample, original);
        check(rescan() && engine->indexForPath(sample) == stableIndex &&
              query("updatedtoken").size() == 1,
              "Review: same-size edit with restored mtime refreshes content without replacing the record");
        service.shutdown();
        fs::remove_all(cache);
    }

    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_optional_content_" + std::to_string(getpid()));
        const auto names = base / "names";
        const auto system = names / "Library" / "Caches";
        const auto offline = base / "offline";
        fs::remove_all(base);
        fs::create_directories(system);
        std::ofstream(names / "local-search.txt") << "local search contents";
        std::ofstream(system / "system-content-only.txt") << "systemcontenttoken";
        ServiceConfig config;
        config.scanRoots = {names.string()};
        config.cachePath = (base / "index").string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        {
            ServiceEngine service(config);
            std::atomic<bool> done{false};
            service.startIncremental([&](uint32_t, bool) { done = true; });
            check(waitForMainFlag(done, 10) && engineHasFileName(service, "local-search", "local-search.txt"),
                  "Review: filesystem fixture has a filename cache before adding content roots");
            service.shutdown();
        }
        config.contentRootsUseMainIndex = false;
        config.contentRoots = {offline.string(), system.string()};
        {
            ServiceEngine service(config);
            std::atomic<bool> done{false};
            std::atomic<bool> indexed{false};
            std::atomic<bool> failed{false};
            service.onStartupFailed = [&](const std::string&) { failed = true; };
            service.onContentIndexComplete = [&](uint32_t) { indexed = true; };
            service.startIncremental([&](uint32_t, bool) { done = true; });
            check(waitForMainFlag(done, 10) && !failed &&
                  engineHasFileName(service, "local-search", "local-search.txt"),
                  "Review: an offline content-only root after a signature change keeps filename search available");
            auto engine = service.safeEngine();
            auto query = [&](const std::string& keyword) {
                return service.safeContentIndex()->query(keyword, 10,
                    [](uint32_t, std::string& path) { return !path.empty(); });
            };
            const auto systemIndex = engine->indexForPath((system / "system-content-only.txt").string());
            check(waitForMainFlag(indexed, 10) && systemIndex != UINT32_MAX &&
                  query("systemcontenttoken").size() == 1 &&
                  engine->query("system-content-only", 10).empty() &&
                  engine->query(system.string() + "/", 10).empty(),
                  "Review: explicit content scope does not expose system files in filename or directory queries");
            auto recent = engine->recentIndices(20);
            check(std::find(recent.begin(), recent.end(), systemIndex) == recent.end(),
                  "Review: recent filenames also honor system scope");
            std::atomic<bool> rebuilt{false};
            service.rebuildIndex([&](uint32_t count, bool didScan) {
                rebuilt = didScan && count > 0;
            });
            check(waitForMainFlag(rebuilt, 10) && !failed &&
                  engineHasFileName(service, "local-search", "local-search.txt"),
                  "Review: an offline independent content root does not block a filename rebuild");
            fs::create_directories(offline);
            std::ofstream(offline / "returned.txt") << "returnedcontenttoken";
            std::atomic<bool> rescanned{false};
            service.rescanSubtree(offline.string(), [&] { rescanned = true; });
            check(waitForMainFlag(rescanned, 10) && query("returnedcontenttoken").size() == 1,
                  "Review: a deferred content root can be indexed when it returns");
            service.shutdown();
        }
        fs::remove_all(base);
    }

    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_content_size_reload_" + std::to_string(getpid()));
        fs::remove_all(base);
        fs::create_directories(base / "files");
        std::ofstream(base / "files" / "large.txt") << "largesizeprobe " << std::string(600 * 1024, 'x');
        std::ofstream(base / "files" / "small.txt") << "smallsizeprobe";
        ServiceConfig config;
        config.scanRoots = {(base / "files").string()};
        config.cachePath = (base / "index").string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        for (auto maxSize : {1024 * 1024, 512 * 1024, 512 * 1024}) {
            ServiceEngine service(config);
            service.setContentMaxFileSize(maxSize);
            std::atomic<bool> done{false};
            service.onContentIndexComplete = [&](uint32_t) { done = true; };
            service.startIncremental([](uint32_t, bool) {});
            const bool allowLarge = maxSize > 512 * 1024;
            auto query = [&](const std::string& keyword) {
                return service.safeContentIndex()->query(keyword, 10,
                    [](uint32_t, std::string& path) { return !path.empty(); });
            };
            check(waitForMainFlag(done, 15) &&
                  service.safeContentIndex()->indexedFileCount() == (allowLarge ? 2 : 1) &&
                  query("largesizeprobe").size() == (allowLarge ? 1 : 0) &&
                  query("smallsizeprobe").size() == 1,
                  "Review: size limit on startup prunes cached oversize files and persists the removal");
            service.shutdown();
        }
        fs::remove_all(base);
    }

    // A configuration change at the end of the first scan must reconcile
    // the new content roots after the startup handoff.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_startup_content_change_" + std::to_string(getpid()));
        const auto names = base / "names";
        const auto oldRoot = base / "old";
        const auto newRoot = base / "new";
        fs::remove_all(base);
        for (const auto& root : {names, oldRoot, newRoot}) fs::create_directories(root);
        std::ofstream(names / "filename.txt") << "name marker";
        std::ofstream(oldRoot / "old.txt") << "old content marker";
        std::ofstream(newRoot / "new.txt") << "new content marker";
        ServiceConfig config;
        config.scanRoots = {names.string()};
        config.contentRootsUseMainIndex = false;
        config.contentRoots = {oldRoot.string()};
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        config.contentRoots = {newRoot.string()};
        std::atomic<bool> changed{false};
        service.startFullScan([&](uint32_t, bool success) {
            if (!success) return;
            service.updateConfig(config);
            changed.store(true, std::memory_order_release);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (service.deferredDrainCountForTests() == 0 && std::chrono::steady_clock::now() < deadline) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        }
        check(changed.load(std::memory_order_acquire) && drainReviewMutations(service, names) &&
              service.safeEngine()->indexForPath((oldRoot / "old.txt").string()) == UINT32_MAX &&
              service.safeContentIndex()->query("new content marker", 1,
                  [](uint32_t, std::string& path) { return !path.empty(); }).size() == 1,
              "Review: changing content roots on first scan reconciles the published index");
        service.shutdown();
        fs::remove_all(base);
    }

    // An absent nested content root must not prevent reconciliation of its parent.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_missing_nested_content_" + std::to_string(getpid()));
        const auto names = base / "files";
        const auto texts = names / "notes";
        fs::remove_all(base);
        fs::create_directories(names);
        std::ofstream(names / "old-file.txt") << "old file";
        ServiceConfig config;
        config.scanRoots = {names.string()};
        config.contentRoots = {texts.string()};
        config.contentRootsUseMainIndex = false;
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        check(startReviewService(service) && engineHasFileName(service, "old-file", "old-file.txt"),
              "Review: a missing nested content root permits initial filename scan");

        fs::remove(names / "old-file.txt");
        std::ofstream(names / "new-file.txt") << "new file";
        auto rescan = [&] {
            auto done = std::make_shared<std::atomic<bool>>(false);
            service.rescanSubtree(names.string(), [done] { done->store(true); });
            return waitForMainFlag(*done, 10);
        };
        check(rescan() && engineHasFileName(service, "new-file", "new-file.txt") &&
              !engineHasFileName(service, "old-file", "old-file.txt"),
              "Review: parent rescan updates siblings while an optional nested content root is absent");

        fs::create_directories(texts);
        std::ofstream(texts / "note.txt") << "returnednestedcontentmarker";
        check(rescan() && service.safeContentIndex()->query("returnednestedcontentmarker", 10,
              [](uint32_t, std::string& path) { return !path.empty(); }).size() == 1,
              "Review: parent rescan indexes contents when the nested root returns");
        auto engine = service.safeEngine();
        const auto notePath = (texts / "note.txt").string();
        const auto noteIndex = engine->indexForPath(notePath);
        const auto parked = base / "parked-notes";
        fs::rename(texts, parked);
        std::ofstream(names / "offline-sibling.txt") << "offline sibling";
        check(rescan() && noteIndex != UINT32_MAX && engine->indexForPath(notePath) == noteIndex &&
              service.safeContentIndex()->isFileIndexed(noteIndex) &&
              engineHasFileName(service, "offline-sibling", "offline-sibling.txt"),
              "Review: an unavailable nested content root keeps cached postings while siblings reconcile");
        fs::rename(parked, texts);
        fs::remove(notePath);
        check(rescan() && engine->indexForPath(notePath) == UINT32_MAX &&
              service.safeContentIndex()->indexedFileCount() == 0,
              "Review: a returning content root reconciles deletions");
        service.shutdown();
        fs::remove_all(base);
    }

    // Old content cache entries can still resolve to a valid filename record
    // after the content scope changes between launches.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_stale_content_scope_" + std::to_string(getpid()));
        const auto names = base / "files";
        const auto texts = names / "notes";
        const auto cache = base / "cache";
        fs::remove_all(base);
        fs::create_directories(texts);
        fs::create_directories(cache);
        const auto excludedPath = (names / "filename-only.txt").string();
        std::ofstream(excludedPath) << "stalecontentmarker";
        std::ofstream(texts / "indexed.txt") << "activecontentmarker";
        ContentIndex seed;
        seed.indexFile(0, excludedPath);
        check(seed.saveToFile((cache / "content_index.bin").string()),
              "Review: seed the content cache with a file now outside the content scope");

        ServiceConfig config;
        config.scanRoots = {names.string()};
        config.contentRoots = {texts.string()};
        config.contentRootsUseMainIndex = false;
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        auto indexed = std::make_shared<std::atomic<bool>>(false);
        service.onContentIndexComplete = [indexed](uint32_t) { indexed->store(true); };
        check(startReviewService(service) && waitForMainFlag(*indexed, 10) &&
              engineHasFileName(service, "filename-only", "filename-only.txt") &&
              service.safeContentIndex()->indexedFileCount() == 1 &&
              !service.safeContentIndex()->isFileIndexed(service.safeEngine()->indexForPath(excludedPath)),
              "Review: startup removes stale content postings without removing filename metadata");
        service.shutdown();
        fs::remove_all(base);
    }

    // A custom content root must work even when filename roots do not cover it.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_independent_content_" + std::to_string(getpid()));
        const auto names = base / "names";
        const auto texts = base / "texts";
        const auto added = base / "later";
        fs::remove_all(base);
        fs::create_directories(names);
        fs::create_directories(texts);
        fs::create_directories(added);
        std::ofstream(names / "filename-only.txt") << "outsidecontentmarker2025";
        std::ofstream(texts / "notes.txt") << "archivemarker 2025";
        std::ofstream(added / "later.txt") << "latermarker 2025";
        ServiceConfig config;
        config.scanRoots = {names.string()};
        config.contentRoots = {texts.string()};
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false;
        config.automaticMaintenanceEnabled = false;
        {
        ServiceEngine service(config);
        std::atomic<bool> contentDone{false};
        service.onContentIndexComplete = [&](uint32_t) { contentDone = true; };
        check(startReviewService(service) && waitForMainFlag(contentDone, 10),
              "Review: startup indexes a content root outside filename roots");
        auto query = [&](const std::string& keyword) {
            return service.safeContentIndex()->query(keyword, 10,
                [&](uint32_t, std::string& path) { return service.isContentPathAllowed(path); });
        };
        check(query("2025").size() == 1 && query("outsidecontentmarker2025").empty(),
              "Review: independent content scope finds text without broadening content coverage");
        auto engine = service.safeEngine();
        check(engine->query("notes").empty() && engine->query("ext:txt", 1).size() == 1 &&
              engine->getRecord(engine->query("ext:txt", 1).front()).name == "filename-only.txt",
              "Review: content-only metadata is filtered before filename result limits");
        check(engine->query(texts.string() + "/*").empty(),
              "Review: directory-list queries respect filename scope");
        bool recentScoped = true;
        for (auto index : engine->recentIndices(200)) {
            recentScoped = recentScoped && engine->getRecord(index).name != "notes.txt";
        }
        check(recentScoped, "Review: recent files exclude content-only directories");
        config.contentRoots.push_back(added.string());
        service.updateConfig(config);
        check(drainReviewMutations(service, names) && query("2025").size() == 2,
              "Review: adding a content-only directory at runtime discovers its files");
        std::ofstream(texts / "notes.txt") << "updatedarchivemarker 2026";
        service.queueWatcherEventsForTests({
            {(texts / "notes.txt").string(), kFSEventStreamEventFlagItemModified}
        });
        check(drainReviewMutations(service, names) && query("updatedarchivemarker").size() == 1,
              "Review: watcher updates are accepted outside filename roots");
        config.contentRoots = {added.string()};
        service.updateConfig(config);
        check(drainReviewMutations(service, names) && query("updatedarchivemarker").empty(),
              "Review: narrowing content roots immediately excludes the previous scope");
        check(engine->indexForPath((texts / "notes.txt").string()) == UINT32_MAX,
              "Review: narrowing content scope removes orphaned metadata immediately");
        // Shared records must remain when the same directory is a filename root.
        config.scanRoots.push_back(added.string());
        config.contentIndexingEnabled = false;
        service.updateConfig(config);
        check(drainReviewMutations(service, names) && engineHasFileName(service, "later", "later.txt"),
              "Review: disabling content preserves overlapping filename roots");
        config.scanRoots = {names.string()};
        config.contentIndexingEnabled = true;
        service.updateConfig(config);
        check(drainReviewMutations(service, names), "Review: restoring independent scope completes");
        service.shutdown();
        }
        // Cached startup must retain independent content roots as well.
        {
            ServiceEngine restored(config);
            std::atomic<bool> done{false};
            restored.startIncremental([&](uint32_t, bool) { done = true; });
            const bool loaded = waitForMainFlag(done, 15);
            check(loaded && restored.safeEngine()->indexForPath((added / "later.txt").string()) != UINT32_MAX &&
                  !engineHasFileName(restored, "later", "later.txt"),
                  "Review: cached startup retains content metadata without exposing it to filename queries");
            config.contentIndexingEnabled = false;
            restored.updateConfig(config);
            check(drainReviewMutations(restored, names) &&
                  restored.safeEngine()->indexForPath((added / "later.txt").string()) == UINT32_MAX,
                  "Review: disabling content removes content-only metadata");
            restored.shutdown();
        }
        fs::remove_all(base);
    }


    // A large content-only recent set must not crowd out the filename cache.
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        records.push_back({"scope-note.txt", "/names", 1, 10, 1});
        for (int i = 0; i < 240; ++i) {
            records.push_back({"scope-note-" + std::to_string(i) + ".txt", "/content", 1, 10, 100 + i});
        }
        engine.loadRecords(std::move(records));
        engine.setFilenameScope({"/names"}, {});
        auto recent = engine.recentIndices(1);
        check(recent.size() == 1 && engine.getRecord(recent[0]).path == "/names",
              "Review: content-only files cannot fill the filename recent cache");
        for (const auto& query : {"scope-note", "ext:txt", "size:>0", "type:file"}) {
            auto result = engine.query(query, 1);
            check(result.size() == 1 && engine.getRecord(result[0]).path == "/names",
                  "Review: filename visibility precedes limits in term and SIMD filter queries");
        }
        engine.removeByPath("/content/scope-note-0.txt");
        engine.compactRecords();
        recent = engine.recentIndices(1);
        check(recent.size() == 1 && engine.getRecord(recent[0]).path == "/names",
              "Review: compaction preserves scoped recent-file cache");
    }

    // Persist settings through the real service rebuild/shutdown/load path,
    // including empty WALs and a newer runtime maximum over an older base.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_content_config_lifecycle_" + std::to_string(getpid()));
        fs::remove_all(base); fs::create_directories(base / "files");
        std::ofstream(base / "files" / "sample.txt") << "configuration persistence marker";
        ServiceConfig config;
        config.scanRoots = {(base / "files").string()};
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false; config.automaticMaintenanceEnabled = false;
        {
            ServiceEngine service(config);
            std::atomic<bool> done{false};
            service.onContentIndexComplete = [&](uint32_t) { done = true; };
            check(startReviewService(service) && waitForMainFlag(done, 10),
                  "Review: configuration lifecycle starts with indexed text");
            done = false;
            service.requestContentIndexRebuild({}, 5 * 1024 * 1024);
            check(waitForMainFlag(done, 10) && service.safeContentIndex()->getExtensions().empty() &&
                  service.safeContentIndex()->indexedFileCount() == 0,
                  "Review: an empty type list sent through the API rebuild path clears the index");
            check(fs::exists(base / "cache" / "content_index.bin.config"),
                  "Review: empty type configuration is durable before shutdown");
            service.shutdown();
        }
        {
            ServiceEngine service(config);
            service.setContentMaxFileSize(20 * 1024 * 1024);
            std::atomic<bool> done{false};
            service.onContentIndexComplete = [&](uint32_t) { done = true; };
            service.startIncremental([](uint32_t, bool) {});
            check(waitForMainFlag(done, 15) &&
                  service.safeContentIndex()->getExtensions().empty() &&
                  service.safeContentIndex()->indexedFileCount() == 0,
                  "Review: service restart preserves deliberate empty types");
            check(service.safeContentIndex()->getMaxFileSize() == 20 * 1024 * 1024,
                  "Review: older base cannot overwrite runtime maximum size");
            config.contentIndexingEnabled = false;
            service.updateConfig(config);
            check(drainReviewMutations(service, base / "files"), "Review: disabled service drains content work");
            service.rebuildContentIndex({"unmatchedcustom"}, 512 * 1024);
            service.shutdown();
        }
        {
            ServiceEngine service(config);
            check(service.safeContentIndex()->getExtensions() == std::vector<std::string>{"unmatchedcustom"} &&
                  service.safeContentIndex()->getMaxFileSize() == 512 * 1024,
                  "Review: custom types and size survive restart while content indexing is disabled");
            service.shutdown();
        }
        fs::remove_all(base);
    }

    // Disable from a progress callback while the batch is definitely running.
    {
        const auto base = fs::temp_directory_path() /
            ("maceverything_content_cancel_" + std::to_string(getpid()));
        fs::remove_all(base); fs::create_directories(base / "files");
        for (int i = 0; i < 650; ++i) {
            std::ofstream(base / "files" / ("sample-" + std::to_string(i) + ".txt")) << "cancellation marker";
        }
        ServiceConfig config;
        config.scanRoots = {(base / "files").string()}; config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false; config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        std::atomic<bool> disabled{false};
        std::atomic<int> completions{0};
        service.onContentIndexProgress = [&](uint64_t, uint64_t) {
            if (!disabled.exchange(true)) {
                auto off = config; off.contentIndexingEnabled = false;
                service.updateConfig(off);
            }
        };
        service.onContentIndexComplete = [&](uint32_t) { ++completions; };
        check(startReviewService(service) && waitForMainFlag(disabled, 10),
              "Review: content disable is exercised during an active batch");
        check(drainReviewMutations(service, base / "files") && !service.isContentIndexing() &&
              service.safeContentIndex()->indexedFileCount() < 650 && completions.load() == 0,
              "Review: disabling cancels remaining reads and suppresses stale completion");
        service.shutdown(); fs::remove_all(base);
    }


    // Independent exclusions must agree across startup scanning, content reads,
    // watcher updates, subtree polling, pruning, and cached startup.
    for (bool explicitContentRoot : {false, true}) {
        const auto base = fs::temp_directory_path() /
            ("mace_content_cross_scope_" + std::to_string(getpid()) + (explicitContentRoot ? "_explicit" : "_inherited"));
        const auto root = base / "project", vendor = root / "vendor", build = root / "build";
        fs::remove_all(base); fs::create_directories(vendor); fs::create_directories(build);
        std::ofstream(vendor / "vendor.txt") << "vendorcontentmarker";
        std::ofstream(build / "build.txt") << "filenameonlymarker";
        ServiceConfig config;
        config.scanRoots = {root.string()};
        if (explicitContentRoot) config.contentRoots = {root.string()};
        config.excludedPaths = {vendor.string()};
        config.contentExcludedPaths = {build.string()};
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false; config.automaticMaintenanceEnabled = false;
        {
            ServiceEngine service(config);
            std::atomic<bool> contentDone{false};
            service.onContentIndexComplete = [&](uint32_t) { contentDone = true; };
            check(startReviewService(service) && waitForMainFlag(contentDone, 10),
                  "Review: independent exclusions scan completes for inherited and explicit content roots");
            auto engine = service.safeEngine();
            auto query = [&](const std::string& keyword) {
                return service.safeContentIndex()->query(keyword, 10,
                    [&](uint32_t, std::string& path) { return service.isContentPathAllowed(path); });
            };
            check(query("vendorcontentmarker").size() == 1 && engine->query("vendor.txt").empty(),
                  "Review: filename-excluded content-allowed file is scanned and searchable only by content");
            check(query("filenameonlymarker").empty() && engineHasFileName(service, "build", "build.txt"),
                  "Review: content-excluded filename-allowed file stays searchable only by filename");
            std::ofstream(vendor / "vendor.txt") << "updatedvendorcontentmarker extra bytes";
            service.queueWatcherEventsForTests({
                {(vendor / "vendor.txt").string(), kFSEventStreamEventFlagItemModified}
            });
            check(drainReviewMutations(service, root) && query("updatedvendorcontentmarker").size() == 1,
                  "Review: watcher writes obey independent content exclusions");
            std::atomic<bool> rescanned{false};
            service.rescanSubtree(root.string(), [&] { rescanned = true; });
            check(waitForMainFlag(rescanned, 10) && query("updatedvendorcontentmarker").size() == 1,
                  "Review: subtree reconciliation retains independently permitted content");
            config.contentExcludedPaths.push_back((root / "unused").string());
            service.updateConfig(config);
            check(drainReviewMutations(service, root) && query("updatedvendorcontentmarker").size() == 1 &&
                  engine->indexForPath((vendor / "vendor.txt").string()) != UINT32_MAX,
                  "Review: scope cleanup preserves metadata allowed only by independent content rules");
            service.shutdown();
        }
        {
            ServiceEngine restored(config);
            std::atomic<bool> contentDone{false};
            restored.onContentIndexComplete = [&](uint32_t) { contentDone = true; };
            restored.startIncremental([](uint32_t, bool) {});
            check(waitForMainFlag(contentDone, 15) &&
                  restored.safeEngine()->indexForPath((vendor / "vendor.txt").string()) != UINT32_MAX,
                  "Review: independent exclusion metadata survives cached startup");
            config.contentExcludedPaths.push_back(vendor.string());
            restored.updateConfig(config);
            check(drainReviewMutations(restored, root) &&
                  restored.safeEngine()->indexForPath((vendor / "vendor.txt").string()) == UINT32_MAX &&
                  engineHasFileName(restored, "build", "build.txt"),
                  "Review: excluding from both scopes removes metadata without deleting filename-only records");
            restored.shutdown();
        }
        fs::remove_all(base);
    }

    // Destructive prefix operations compare NFC/NFD paths in both directions,
    // with and without trigram acceleration. Similar sibling prefixes survive.
    for (bool trigrams : {false, true}) {
        for (bool decomposedStored : {false, true}) {
            SearchEngineOptions options; options.enablePathTrigramIndex = trigrams;
            SearchEngine engine(options);
            const std::string composed = "/generic/caf\xC3\xA9";
            const std::string decomposed = me::normalizeNFD(composed);
            const auto stored = decomposedStored ? decomposed : composed;
            const auto scanned = decomposedStored ? composed : decomposed;
            FileRecord stable{"stable.txt", stored, 1, 5, 1, 10, 1};
            FileRecord removed{"removed.txt", stored, 1, 6, 1, 11, 1};
            engine.loadRecords({stable, removed, FileRecord{"neighbor.txt", stored + "-neighbor", 1, 5, 1}});
            const auto stableIndex = engine.indexForPath(stored + "/stable.txt");
            auto fresh = stable; fresh.path = scanned;
            auto invalidated = engine.reconcileSubtree(scanned + "/", {fresh});
            check(invalidated.size() == 1 && engine.indexForPath(stored + "/stable.txt") == stableIndex &&
                  engine.indexForPath(stored + "/removed.txt") == UINT32_MAX && engine.liveRecordCount() == 2,
                  "Review: normalized reconciliation removes missing records and preserves stable IDs and siblings");
            fresh.size = 9;
            invalidated = engine.reconcileSubtree(scanned, {fresh});
            check(invalidated.size() == 1 && engine.liveRecordCount() == 2 &&
                  engine.indexForPath(scanned + "/stable.txt") != UINT32_MAX,
                  "Review: normalized changed record replaces the prior encoding without duplicates");
            check(engine.removeByPathPrefix(stored) == 1 && engine.liveRecordCount() == 1,
                  "Review: prefix deletion handles alternate Unicode encoding and component boundaries");
        }
    }

    {
        SearchEngine engine;
        engine.loadRecords({FileRecord{"unchanged.txt", "/scope", 1, 1, 1}});
        engine.setFilenameScope({"/scope"}, {});
        auto epoch = [&] {
            QueryTimingInfo timing; QueryCandidateScope scope;
            engine.queryAdvanced("size:>0", 10, true, timing, 0, nullptr, &scope);
            return scope.observedEpoch;
        };
        const auto before = epoch();
        engine.setFilenameScope({"/scope"}, {});
        check(epoch() == before, "Review: identical filename scope preserves query narrowing epoch");
        engine.setFilenameScope({"/elsewhere"}, {});
        check(epoch() != before && engine.query("unchanged").empty(),
              "Review: changed filename scope invalidates narrowing and changes visible results");
    }


    // Explicitly selecting an empty independent content scope must not fall
    // back to filename folders, at startup, after a config change, or on reload.
    {
        const auto base = fs::temp_directory_path() / ("mace_empty_content_scope_" + std::to_string(getpid()));
        const auto root = base / "files";
        fs::remove_all(base); fs::create_directories(root);
        std::ofstream(root / "sample.txt") << "emptyscopemarker";
        ServiceConfig config;
        config.scanRoots = {root.string()}; config.contentRootsUseMainIndex = false;
        config.cachePath = (base / "cache").string();
        config.realtimeMonitoring = false; config.automaticMaintenanceEnabled = false;
        {
            ServiceEngine service(config);
            std::atomic<bool> done{false};
            service.onContentIndexComplete = [&](uint32_t) { done = true; };
            check(startReviewService(service) && waitForMainFlag(done, 10) &&
                  service.safeContentIndex()->indexedFileCount() == 0 &&
                  !service.isContentPathAllowed((root / "sample.txt").string()),
                  "Review: explicit empty content scope indexes no filename-root contents");
            check(engineHasFileName(service, "sample", "sample.txt"),
                  "Review: empty content scope preserves filename search");
            config.contentRootsUseMainIndex = true;
            service.updateConfig(config);
            check(drainReviewMutations(service, root), "Review: enabling inherited content scope drains");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (service.safeContentIndex()->indexedFileCount() != 1 && std::chrono::steady_clock::now() < deadline)
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
            check(service.safeContentIndex()->indexedFileCount() == 1,
                  "Review: inherited empty core roots still use filename folders");
            config.contentRootsUseMainIndex = false;
            service.updateConfig(config);
            check(drainReviewMutations(service, root) && service.safeContentIndex()->indexedFileCount() == 0,
                  "Review: clearing independent folders removes prior content postings");
            std::ofstream(root / "sample.txt") << "modifiedemptyscopemarker";
            service.queueWatcherEventsForTests({{(root / "sample.txt").string(), kFSEventStreamEventFlagItemModified}});
            check(drainReviewMutations(service, root) && service.safeContentIndex()->indexedFileCount() == 0,
                  "Review: watcher changes cannot repopulate an empty content scope");
            service.shutdown();
        }
        {
            ServiceEngine service(config);
            std::atomic<bool> done{false};
            service.onContentIndexComplete = [&](uint32_t) { done = true; };
            service.startIncremental([](uint32_t, bool) {});
            check(waitForMainFlag(done, 15) && service.safeContentIndex()->indexedFileCount() == 0 &&
                  engineHasFileName(service, "sample", "sample.txt"),
                  "Review: explicit empty content scope survives cached startup");
            service.shutdown();
        }
        fs::remove_all(base);
    }

    // Dictionary coordination covers exact root records, mixed normalization,
    // and unchanged IDs even when the whole encoded path is neither NFC nor NFD.
    {
        const std::string nfc = "/generic/caf\xC3\xA9/r\xC3\xA9sum\xC3\xA9";
        const std::string mixed = "/generic/cafe\xCC\x81/r\xC3\xA9sume\xCC\x81";
        SearchEngine engine;
        FileRecord stable{"stable.txt", mixed, 1, 1, 1};
        engine.loadRecords({stable, FileRecord{"r\xC3\xA9sume\xCC\x81", "/generic/cafe\xCC\x81", 2, 0, 1},
                            FileRecord{"gone.txt", mixed, 1, 1, 1},
                            FileRecord{"sibling.txt", mixed + "-neighbor", 1, 1, 1}});
        const auto id = engine.indexForPath(mixed + "/stable.txt");
        auto fresh = stable; fresh.path = nfc;
        check(engine.reconcileSubtree(nfc, {fresh}).size() == 2 &&
              engine.indexForPath(mixed + "/stable.txt") == id && engine.liveRecordCount() == 2,
              "Review: Unicode dictionary coordination handles mixed normalization and exact subtree root");
        check(engine.removeByPathPrefix(nfc) == 1 && engine.liveRecordCount() == 1,
              "Review: Unicode dictionary prefix deletion preserves a similar sibling");
    }

    // A disappeared scan root must never look like a successful empty scan.
    {
        DirectoryScanner scanner;
        const auto missing = fs::temp_directory_path() /
            ("maceverything_missing_root_" + std::to_string(getpid()));
        fs::remove_all(missing);
        scanner.scan(missing.string());
        check(!scanner.isComplete(), "Review: inaccessible scan root is incomplete");
    }

    // An unplugged external volume is deferred only after it was classified
    // while mounted. An unknown or network /Volumes path is a hard failure.
    // A missing folder on a mounted volume remains a hard failure too.
    PathUtils::setVolumeKindStorePath("");
    const std::string missingVolume = "/Volumes/maceverything_unmounted_" +
        std::to_string(getpid());
    const std::string missingNetwork = "/Volumes/maceverything_nas_" +
        std::to_string(getpid());
    {
        DirectoryScanner scanner;
        scanner.scan(missingVolume);
        check(!scanner.isComplete(), "Review: unknown /Volumes root is not deferred");
        check(scanner.deferredVolumeCount() == 0, "Review: unknown /Volumes root is not counted as deferred");
    }
    {
        PathUtils::rememberVolumeKind(missingNetwork, PathUtils::VolumeKind::Network, "nas-uuid");
        DirectoryScanner scanner;
        scanner.scan(missingNetwork);
        check(!scanner.isComplete(), "Review: offline network volume is not deferred");
        check(scanner.deferredVolumeCount() == 0, "Review: offline network volume is not counted as deferred");
        check(!PathUtils::isUnpluggedRemovableVolume(missingNetwork),
              "Review: offline network volume is not an unplugged external disk");
    }
    {
        PathUtils::rememberVolumeKind(missingVolume, PathUtils::VolumeKind::External, "usb-uuid");
        PathUtils::noteIndexedVolumeIdentity(missingVolume, "usb-uuid");
        DirectoryScanner scanner;
        scanner.scan(missingVolume);
        check(scanner.isComplete(), "Review: unplugged external volume root is deferred");
        check(scanner.deferredVolumeCount() == 1, "Review: unplugged external volume is counted");
        check(scanner.reachableRootCount() == 0, "Review: unplugged external volume is not reachable");
        check(scanner.takeResults().empty(), "Review: deferred volume adds no records");
    }
    if (PathUtils::isReachableDirectory("/Volumes/Macintosh HD")) {
        check(!PathUtils::isUnpluggedRemovableVolume("/Volumes/Macintosh HD"),
              "Review: boot-volume symlink is not an unplugged disk");
    }
    {
        const std::string reused = "/Volumes/maceverything_reused_" + std::to_string(getpid());
        PathUtils::rememberVolumeKind(reused, PathUtils::VolumeKind::External, "usb-uuid");
        PathUtils::noteIndexedVolumeIdentity(reused, "nas-uuid");
        check(!PathUtils::isUnpluggedRemovableVolume(reused),
              "Review: external name reused by another volume is not pruned");
        const std::string unverified = "/Volumes/maceverything_unverified_" + std::to_string(getpid());
        PathUtils::rememberVolumeKind(unverified, PathUtils::VolumeKind::External, "usb-uuid");
        check(!PathUtils::isUnpluggedRemovableVolume(unverified),
              "Review: external volume without indexed identity is not pruned");
        check(PathUtils::volumeKindFromTraits(true, false, true, true) == PathUtils::VolumeKind::Network,
              "Review: non-local volume trait is network");
        check(PathUtils::volumeKindFromTraits(true, true, true, false) == PathUtils::VolumeKind::External,
              "Review: local non-internal volume trait is external");
        check(PathUtils::volumeKindFromTraits(true, true, true, true) == PathUtils::VolumeKind::Fixed,
              "Review: internal volume trait is fixed");
        check(PathUtils::volumeKindFromTraits(false, false, false, false) == PathUtils::VolumeKind::Unknown,
              "Review: missing volume traits stay unknown");
        PathUtils::setMountedVolumeInspectorForTests(+[](const std::string& path) {
            PathUtils::MountedVolumeTraits traits;
            if (path.find("Share") != std::string::npos) {
                traits.kind = PathUtils::VolumeKind::Network;
                traits.uuid = "nas-uuid";
            } else {
                traits.kind = PathUtils::VolumeKind::External;
                traits.uuid = "usb-uuid";
            }
            return traits;
        });
        PathUtils::observeVolumeKind("/Volumes/maceverything_Share");
        check(PathUtils::rememberedVolumeKind("/Volumes/maceverything_Share") == PathUtils::VolumeKind::Network,
              "Review: injected network traits are stored as network");
        PathUtils::observeVolumeKind("/Volumes/maceverything_Disk");
        check(PathUtils::rememberedVolumeClassification("/Volumes/maceverything_Disk").uuid == "usb-uuid",
              "Review: injected external traits store the volume UUID");
        PathUtils::setMountedVolumeInspectorForTests(nullptr);
    }
    {
        const auto present = fs::temp_directory_path() /
            ("maceverything_present_root_" + std::to_string(getpid()));
        fs::remove_all(present);
        fs::create_directories(present);
        std::ofstream(present / "keep.txt") << "keep";
        DirectoryScanner scanner;
        scanner.scan(std::vector<std::string>{
            present.string(),
            missingVolume
        });
        check(scanner.isComplete(), "Review: present roots complete while a volume is absent");
        bool found = false;
        for (const auto& record : scanner.takeResults()) {
            if (record.name == "keep.txt") found = true;
        }
        check(found, "Review: present root is indexed while a volume is absent");
        fs::remove_all(present);
    }
    {
        struct statfs* mounts = nullptr;
        const int mountCount = getmntinfo_r_np(&mounts, MNT_NOWAIT);
        std::string mounted;
        if (mountCount > 0 && mounts) {
            for (int i = 0; i < mountCount; ++i) {
                const char* mountPoint = mounts[i].f_mntonname;
                if (!mountPoint || mountPoint[0] == '\0') continue;
                const std::string point = mountPoint;
                if (point.rfind("/Volumes/", 0) == 0 && point.size() > std::string("/Volumes/").size()) {
                    mounted = point;
                    break;
                }
            }
        }
        std::free(mounts);
        if (!mounted.empty()) {
            DirectoryScanner scanner;
            scanner.scan(mounted + "/maceverything_missing_child_" + std::to_string(getpid()));
            check(!scanner.isComplete(),
                  "Review: missing folder on a mounted volume is still incomplete");
        }
    }

    // Startup must index the reachable roots when one configured root is an
    // unplugged external volume, and must not ask the user to remove it.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_unmounted_startup_" + std::to_string(getpid()));
        const auto present = cache / "present";
        fs::remove_all(cache);
        fs::create_directories(present);
        std::ofstream(present / "keep.txt") << "keep";

        ServiceConfig config;
        config.scanRoot = present.string();
        config.scanRoots = {
            present.string(),
            missingVolume
        };
        writeVolumeKindFile(cache / "volume-kinds.tsv", "external", "usb-uuid", "usb-uuid", missingVolume);
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        std::atomic<bool> startupFailed{false};
        std::atomic<bool> completionCalled{false};
        std::atomic<uint32_t> completionCount{0};
        std::atomic<bool> didScan{false};
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.onStartupFailed = [&](const std::string&) {
            startupFailed.store(true, std::memory_order_release);
        };
        service.startIncremental([&](uint32_t count, bool didFullScan) {
            completionCalled.store(true, std::memory_order_release);
            completionCount.store(count, std::memory_order_release);
            didScan.store(didFullScan, std::memory_order_release);
            dispatch_semaphore_signal(done);
        });
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);

        check(completed && completionCalled.load(std::memory_order_acquire) &&
              !startupFailed.load(std::memory_order_acquire) &&
              didScan.load(std::memory_order_acquire) &&
              completionCount.load(std::memory_order_acquire) > 0,
              "Review: unmounted volume does not block startup of other roots");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A saved external classification must survive a reload, and an offline
    // network root must block rebuild before any index file is removed.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_volume_kinds_" + std::to_string(getpid()));
        fs::remove_all(cache);
        fs::create_directories(cache);
        const auto store = cache / "volume-kinds.tsv";
        const std::string persisted = "/Volumes/maceverything_persisted_" +
            std::to_string(getpid());
        {
            std::ofstream out(store);
            out << "v1\nexternal " << persisted.size() << ' ' << persisted << '\n';
        }
        const std::string poison = "/Volumes/maceverything_poison_" + std::to_string(getpid());
        PathUtils::setVolumeKindStorePath("");
        PathUtils::rememberVolumeKind(poison, PathUtils::VolumeKind::External, "poison-uuid");
        PathUtils::noteIndexedVolumeIdentity(poison, "poison-uuid");
        PathUtils::setVolumeKindStorePath(store.string());
        PathUtils::loadVolumeKinds();
        check(!PathUtils::isUnpluggedRemovableVolume(poison),
              "Review: switching the classification file drops the previous cache");
        check(!PathUtils::isUnpluggedRemovableVolume(persisted),
              "Review: v1 classification without a UUID is not pruned");
        writeVolumeKindFile(store, "external", "usb-uuid", "usb-uuid", persisted);
        PathUtils::loadVolumeKinds();
        check(PathUtils::isUnpluggedRemovableVolume(persisted),
              "Review: matching external UUID is unplugged when missing");
        PathUtils::setVolumeKindStorePath("");
        fs::remove_all(cache);
    }
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_nas_rebuild_" + std::to_string(getpid()));
        fs::remove_all(cache);
        fs::create_directories(cache);
        const auto sentinel = cache / "index.v6";
        {
            std::ofstream out(sentinel);
            out << "keep";
        }
        const std::string nas = "/Volumes/maceverything_rebuild_nas_" +
            std::to_string(getpid());
        writeVolumeKindFile(cache / "volume-kinds.tsv", "network", "nas-uuid", "nas-uuid", nas);
        const std::string poison = "/Volumes/maceverything_rebuild_poison_" + std::to_string(getpid());
        PathUtils::setVolumeKindStorePath("");
        PathUtils::rememberVolumeKind(poison, PathUtils::VolumeKind::External, "poison-uuid");
        PathUtils::noteIndexedVolumeIdentity(poison, "poison-uuid");

        ServiceConfig config;
        config.scanRoot = nas;
        config.scanRoots = {nas};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        std::atomic<bool> startupFailed{false};
        std::atomic<bool> completionCalled{false};
        service.onStartupFailed = [&](const std::string&) {
            startupFailed.store(true, std::memory_order_release);
        };
        service.rebuildIndex([&](uint32_t, bool) {
            completionCalled.store(true, std::memory_order_release);
        });
        check(startupFailed.load(std::memory_order_acquire) &&
              completionCalled.load(std::memory_order_acquire),
              "Review: offline network volume blocks index rebuild");
        std::ifstream saved(sentinel);
        std::string body;
        std::getline(saved, body);
        check(body == "keep", "Review: offline network volume keeps the old index file");
        check(PathUtils::isUnpluggedRemovableVolume(poison),
              "Review: a service keeps its volume classifications out of the process-global store");
        {
            std::ifstream kinds(cache / "volume-kinds.tsv");
            std::string kindsBody((std::istreambuf_iterator<char>(kinds)),
                                  std::istreambuf_iterator<char>());
            check(kindsBody.find("nas-uuid") != std::string::npos &&
                  kindsBody.find("poison-uuid") == std::string::npos,
                  "Review: constructing a service does not rewrite another cache's volume file");
        }
        service.shutdown();
        PathUtils::setVolumeKindStorePath("");
        fs::remove_all(cache);
    }

    // A corrupt length must be rejected. It must not wrap and throw during startup.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_volume_kinds_corrupt_" + std::to_string(getpid()));
        fs::remove_all(cache);
        fs::create_directories(cache);
        const std::string bogus = "/Volumes/maceverything_corrupt_" + std::to_string(getpid());
        {
            std::ofstream out(cache / "volume-kinds.tsv");
            out << "v2\nexternal " << std::numeric_limits<unsigned long>::max()
                << " x 1 a 0  " << bogus.size() << ' ' << bogus << '\n';
        }
        PathUtils::setVolumeKindStorePath((cache / "volume-kinds.tsv").string());
        PathUtils::loadVolumeKinds();
        check(!PathUtils::isUnpluggedRemovableVolume(bogus),
              "Review: an overflowing volume-kinds length is ignored");
        PathUtils::setVolumeKindStorePath("");
        fs::remove_all(cache);
    }

    // Mount lookup errors stay distinct from "not mounted", and each service
    // writes only its own classification file.
    {
        const std::string absent = "/Volumes/maceverything_mount_" + std::to_string(getpid());
        PathUtils::rememberVolumeKind(absent, PathUtils::VolumeKind::External, "usb-uuid");
        PathUtils::noteIndexedVolumeIdentity(absent, "usb-uuid");
        PathUtils::setMountTableOverrideForTests(true, true);
        check(!PathUtils::isUnpluggedRemovableVolume(absent),
              "Review: a mount-table failure does not prune an external volume");
        check(!PathUtils::isNetworkFilesystem(absent + "/child"),
              "Review: a mount-table failure does not invent a network filesystem");
        PathUtils::setMountTableOverrideForTests(true, false, {});
        check(PathUtils::isUnpluggedRemovableVolume(absent),
              "Review: an empty mount table leaves a missing external volume unplugged");
        PathUtils::setMountTableOverrideForTests(
            true, false, {PathUtils::MountTableEntry{absent, MNT_LOCAL}});
        check(!PathUtils::isUnpluggedRemovableVolume(absent),
              "Review: a mounted volume name is not treated as unplugged");
        PathUtils::setMountTableOverrideForTests(
            true, false, {PathUtils::MountTableEntry{"/Volumes/maceverything_share", 0}});
        check(PathUtils::isNetworkFilesystem("/Volumes/maceverything_share/pending"),
              "Review: a non-local mount table entry keeps the network scan policy");
        PathUtils::setMountTableOverrideForTests(false, false);
        PathUtils::setVolumeKindStorePath("/tmp/maceverything-volume-reset");
        PathUtils::setVolumeKindStorePath("");

        const auto cacheA = fs::temp_directory_path() /
            ("maceverything_volume_store_a_" + std::to_string(getpid()));
        const auto cacheB = fs::temp_directory_path() /
            ("maceverything_volume_store_b_" + std::to_string(getpid()));
        fs::remove_all(cacheA);
        fs::remove_all(cacheB);
        fs::create_directories(cacheA);
        fs::create_directories(cacheB);
        const std::string volA = "/Volumes/maceverything_store_a_" + std::to_string(getpid());
        const std::string volB = "/Volumes/maceverything_store_b_" + std::to_string(getpid());
        PathUtils::VolumeKindStore storeA;
        PathUtils::VolumeKindStore storeB;
        PathUtils::setVolumeKindStorePath(storeA, (cacheA / "volume-kinds.tsv").string());
        PathUtils::setVolumeKindStorePath(storeB, (cacheB / "volume-kinds.tsv").string());
        PathUtils::rememberVolumeKind(storeA, volA, PathUtils::VolumeKind::External, "uuid-a");
        PathUtils::noteIndexedVolumeIdentity(storeA, volA, "uuid-a");
        PathUtils::rememberVolumeKind(storeB, volB, PathUtils::VolumeKind::Network, "uuid-b");
        PathUtils::noteIndexedVolumeIdentity(storeB, volB, "uuid-b");
        check(PathUtils::isUnpluggedRemovableVolume(storeA, volA),
              "Review: one volume store can prune its own external disk");
        check(!PathUtils::isUnpluggedRemovableVolume(storeB, volA),
              "Review: another volume store does not see the first store's classification");
        std::ifstream fileA(cacheA / "volume-kinds.tsv");
        std::string bodyA((std::istreambuf_iterator<char>(fileA)), std::istreambuf_iterator<char>());
        std::ifstream fileB(cacheB / "volume-kinds.tsv");
        std::string bodyB((std::istreambuf_iterator<char>(fileB)), std::istreambuf_iterator<char>());
        check(bodyA.find("uuid-a") != std::string::npos && bodyA.find("uuid-b") == std::string::npos,
              "Review: the first volume store file does not receive the second store's UUID");
        check(bodyB.find("uuid-b") != std::string::npos && bodyB.find("uuid-a") == std::string::npos,
              "Review: the second volume store file does not receive the first store's UUID");
        fs::remove_all(cacheA);
        fs::remove_all(cacheB);

        check(PathUtils::scannedPathCoversConfiguredVolumeRoots(
                  "/Volumes/Disk", {"/Volumes/Disk/Photos", "/tmp/other"}),
              "Review: rescanning a volume root covers that volume's configured roots");
        check(!PathUtils::scannedPathCoversConfiguredVolumeRoots(
                  "/Volumes/Disk/Photos", {"/Volumes/Disk/Photos", "/Volumes/Disk/Docs"}),
              "Review: a partial subtree does not cover every root on the volume");
        check(PathUtils::scannedPathCoversConfiguredVolumeRoots(
                  "/Volumes/Disk/Photos", {"/Volumes/Disk/Photos", "/Users/username"}),
              "Review: the only configured root on a volume can record its UUID");
        check(!PathUtils::scannedPathCoversConfiguredVolumeRoots(
                  "/Users/username/Desktop", {"/Users/username"}),
              "Review: a path outside /Volumes does not update a volume identity");
    }

    // A removal queued during a scan must not delete a path that is still
    // present when the scan publishes. A later rename must update that engine.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_rename_lifecycle_" + std::to_string(getpid()));
        const auto root = cache / "files";
        fs::remove_all(cache);
        fs::create_directories(root);
        {
            std::ofstream out(root / "old-name.txt");
            out << "keep";
        }
        for (int i = 0; i < 4000; ++i) {
            std::ofstream out(root / ("pad-" + std::to_string(i) + ".txt"));
            out << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(done);
        });
        service.removeSubtree(root.string(), [](uint32_t) {});
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);

        bool kept = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            kept = false;
            auto engine = service.safeEngine();
            if (engine) {
                for (uint32_t idx : engine->query("old-name", 10)) {
                    if (engine->getRecord(idx).name == "old-name.txt") kept = true;
                }
            }
            dispatch_semaphore_t pause = dispatch_semaphore_create(0);
            dispatch_semaphore_wait(pause, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC));
            dispatch_release(pause);
        }
        check(completed && kept,
              "Review: deferred removal does not delete a path mounted again after the scan");

        fs::rename(root / "old-name.txt", root / "new-name.txt");
        service.refreshRenamedPath((root / "old-name.txt").string(),
                                   (root / "new-name.txt").string());
        bool renamed = false;
        for (int attempt = 0; attempt < 50 && !renamed; ++attempt) {
            auto engine = service.safeEngine();
            if (engine) {
                for (uint32_t idx : engine->query("new-name", 10)) {
                    if (engine->getRecord(idx).name == "new-name.txt") renamed = true;
                }
            }
            if (!renamed) {
                dispatch_semaphore_t pause = dispatch_semaphore_create(0);
                dispatch_semaphore_wait(pause, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC));
                dispatch_release(pause);
            }
        }
        check(renamed, "Review: rename refresh updates the published engine");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A rename that arrives while the full scan flag is set must land on the
    // engine that scan publishes, not on the engine it replaces.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_rename_during_scan_" + std::to_string(getpid()));
        const auto root = cache / "files";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "old-name.txt") << "keep";
        for (int i = 0; i < 3000; ++i) {
            std::ofstream(root / ("pad-" + std::to_string(i) + ".txt")) << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(done);
        });
        check(service.isScanning(), "Review: full scan owns the index before it returns");
        fs::rename(root / "old-name.txt", root / "new-name.txt");
        std::ofstream(root / "arrived-during-scan.txt") << "new";
        service.refreshRenamedPath((root / "old-name.txt").string(),
                                   (root / "new-name.txt").string());
        std::atomic<bool> rescanDone{false};
        service.rescanSubtree(root.string(), [&] { rescanDone.store(true, std::memory_order_release); });
        std::atomic<bool> removeDone{false};
        std::atomic<uint32_t> removedCount{999};
        // The root is still mounted. A removal queued during the scan must not
        // erase it after the scan publishes.
        service.removeSubtree(root.string(), [&](uint32_t removed) {
            removedCount.store(removed, std::memory_order_release);
            removeDone.store(true, std::memory_order_release);
        });
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);
        const bool callbacks = waitForMainFlag(rescanDone, 20) && waitForMainFlag(removeDone, 5);

        bool renamed = false;
        bool arrived = false;
        for (int attempt = 0; attempt < 50 && !(renamed && arrived); ++attempt) {
            renamed = engineHasFileName(service, "new-name", "new-name.txt");
            arrived = engineHasFileName(service, "arrived-during-scan", "arrived-during-scan.txt");
            if (!(renamed && arrived)) {
                dispatch_semaphore_t pause = dispatch_semaphore_create(0);
                dispatch_semaphore_wait(pause, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC));
                dispatch_release(pause);
            }
        }
        check(completed && callbacks && renamed && arrived &&
              removedCount.load(std::memory_order_acquire) == 0,
              "Review: rename, rescan, and removal during a full scan land on the published engine");
        service.shutdown();
        fs::remove_all(cache);
    }

    // The first scan can fail after volume work was queued. Those completions
    // still have to run.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_failed_scan_deferred_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto missing = cache / "missing-root";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "keep.txt") << "keep";
        for (int i = 0; i < 2000; ++i) {
            std::ofstream(root / ("pad-" + std::to_string(i) + ".txt")) << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string(), missing.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        std::atomic<bool> startupFailed{false};
        service.onStartupFailed = [&](const std::string&) {
            startupFailed.store(true, std::memory_order_release);
        };
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool ok) {
            if (!ok) dispatch_semaphore_signal(done);
        });
        check(service.isScanning(), "Review: failed scan still owns the index while it runs");
        std::atomic<bool> removeDone{false};
        std::atomic<bool> rescanDone{false};
        service.removeSubtree(root.string(), [&](uint32_t) {
            removeDone.store(true, std::memory_order_release);
        });
        service.rescanSubtree(root.string(), [&] {
            rescanDone.store(true, std::memory_order_release);
        });
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);
        const bool callbacks = waitForMainFlag(removeDone, 20) && waitForMainFlag(rescanDone, 20);
        bool kept = false;
        for (int attempt = 0; attempt < 40 && !kept; ++attempt) {
            kept = engineHasFileName(service, "keep", "keep.txt");
            if (!kept) {
                dispatch_semaphore_t pause = dispatch_semaphore_create(0);
                dispatch_semaphore_wait(pause, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC));
                dispatch_release(pause);
            }
        }
        check(completed && startupFailed.load(std::memory_order_acquire) &&
              callbacks && kept,
              "Review: a failed first scan still finishes deferred removal and rescan");
        service.shutdown();
        fs::remove_all(cache);
    }

    // Rescanning a parent must retain the parent's own searchable record.
    // The scan root itself has no record, so deleting its direct child would
    // not expose this regression.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_rescan_parent_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto left = root / "left";
        const auto right = root / "right";
        fs::remove_all(cache);
        fs::create_directories(left / "deleted" / "nested");
        fs::create_directories(left / "moved");
        fs::create_directories(right);
        std::ofstream(left / "deleted" / "nested" / "gone.txt") << "gone";
        std::ofstream(left / "moved" / "kept.txt") << "kept";
        ServiceConfig config;
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        const bool ready = startReviewService(service);
        auto engine = service.safeEngine();
        auto hasPath = [&](const fs::path& path) {
            return engine && engine->indexForPath(path.string()) != UINT32_MAX;
        };
        check(ready && hasPath(left) && hasPath(right),
              "Review: parent rescan starts with both parent records indexed");
        fs::remove_all(left / "deleted");
        service.queueWatcherEventsForTests({
            {(left / "deleted").string(), kFSEventStreamEventFlagItemRemoved}
        });
        const bool removed = drainReviewMutations(service, root);
        check(removed && hasPath(left) && !hasPath(left / "deleted" / "nested" / "gone.txt"),
              "Review: deleting a nested directory preserves its indexed parent");
        fs::rename(left / "moved", right / "moved");
        service.queueWatcherEventsForTests({
            {fs::canonical(right / "moved").string(), kFSEventStreamEventFlagItemRenamed}
        });
        const bool renamed = drainReviewMutations(service, root);
        check(renamed && hasPath(left) && hasPath(right) &&
              !hasPath(left / "moved") && !hasPath(left / "moved" / "kept.txt") &&
              hasPath(right / "moved") && hasPath(right / "moved" / "kept.txt"),
              "Review: directory rename preserves both parents and replaces descendant paths");
        fs::rename(right / "moved", cache / "moved-out");
        service.queueWatcherEventsForTests({
            {(right / "moved").string(), kFSEventStreamEventFlagItemRenamed}
        });
        const bool movedOut = drainReviewMutations(service, root);
        check(movedOut && hasPath(right) && !hasPath(right / "moved") &&
              !hasPath(right / "moved" / "kept.txt") && !hasPath(cache / "moved-out" / "kept.txt"),
              "Review: an old-path-only directory rename removes descendants moved outside the root");
        // A root rename notification must reconcile inside the root, never
        // scan its parent. Also reject lexical ../ escapes with hidden files
        // enabled, so hidden-name pruning cannot accidentally hide the bug.
        config.includeHidden = true;
        service.updateConfig(config);
        fs::create_directories(cache / "outside");
        std::ofstream(cache / "outside" / "outside.txt") << "outside";
        std::ofstream(root / "root-event.txt") << "discovered by root event";
        service.queueWatcherEventsForTests({
            {root.string(), kFSEventStreamEventFlagItemRenamed},
            {(root / ".." / "outside").string(), kFSEventStreamEventFlagMustScanSubDirs}
        });
        const bool rootDrained = drainReviewMutations(service, root);
        check(rootDrained && hasPath(root / "root-event.txt") &&
              !hasPath(cache / "outside" / "outside.txt"),
              "Review: root events stay inside the configured root and reject ../ escapes");
        service.shutdown();
        fs::remove_all(cache);
    }

    // Both filename and content metadata survive non-missing lstat errors.
    // Fault injection is per service and also covers the directory preflight:
    // an inaccessible directory must not trigger a destructive parent rescan.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_event_stat_errors_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto dir = root / "directory";
        const auto file = dir / "keep.txt";
        fs::remove_all(cache);
        fs::create_directories(dir);
        std::ofstream(file) << "original searchable content";
        ServiceConfig config;
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        const bool ready = startReviewService(service);
        // Finish content startup before changing the file or injecting events.
        std::atomic<bool> contentReady{false};
        service.onContentIndexComplete = [&](uint32_t) { contentReady = true; };
        config.contentIndexingEnabled = true;
        service.updateConfig(config);
        check(ready && waitForMainFlag(contentReady, 10),
              "Review: content startup finishes before injecting file event stat errors");
        auto engine = service.safeEngine();
        auto content = service.safeContentIndex();
        content->setExtensions({"txt"});
        const auto index = engine->indexForPath(file.string());
        const auto dirIndex = engine->indexForPath(dir.string());
        const auto original = engine->getRecord(index);
        ContentFileInfo before {};
        check(ready && index != UINT32_MAX && dirIndex != UINT32_MAX &&
              content->getFileInfo(index, before),
              "Review: stat-error test starts with filename and content metadata");
        std::ofstream(file) << "changed content with a different length";
        for (const int error : {EACCES, EIO}) {
            service.setEventLstatErrorForTests(error);
            service.queueWatcherEventsForTests({
                {file.string(), kFSEventStreamEventFlagItemModified},
                {dir.string(), kFSEventStreamEventFlagItemRemoved}
            });
            const bool drained = drainReviewMutations(service, root);
            ContentFileInfo after {};
            check(drained && engine->indexForPath(file.string()) == index &&
                  engine->indexForPath(dir.string()) == dirIndex &&
                  engine->getRecord(index).size == original.size &&
                  content->getFileInfo(index, after) && after.contentHash == before.contentHash &&
                  after.lastModTime == before.lastModTime,
                  error == EACCES ? "Review: EACCES preserves file, directory, and content metadata"
                                  : "Review: EIO preserves file, directory, and content metadata");
        }
        service.setEventLstatErrorForTests(0);
        service.queueWatcherEventsForTests({{file.string(), kFSEventStreamEventFlagItemModified}});
        const bool retried = drainReviewMutations(service, root);
        const auto refreshedIndex = engine->indexForPath(file.string());
        check(retried && refreshedIndex != UINT32_MAX && content->isFileIndexed(refreshedIndex) &&
              engine->getRecord(refreshedIndex).size == fs::file_size(file),
              "Review: a later successful event refreshes metadata after lstat errors");
        // ENOTDIR must still delete a missing descendant, not preserve it as
        // an I/O error. Use Modified to exercise the common stat result path.
        fs::remove_all(dir);
        std::ofstream(dir) << "now a regular file";
        service.queueWatcherEventsForTests({{file.string(), kFSEventStreamEventFlagItemModified}});
        const bool missing = drainReviewMutations(service, root);
        check(missing && engine->indexForPath(file.string()) == UINT32_MAX &&
              !content->isFileIndexed(refreshedIndex),
              "Review: ENOTDIR still removes the missing filename and content entry");
        service.shutdown();
        fs::remove_all(cache);
    }

    // An explicit nested root bypasses ancestor pruning during the full scan.
    // Direct events and subsequent broad rescans must use the same scope.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_overlapping_roots_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto explicitRoot = root / "node_modules" / "pkg";
        const auto sibling = root / "node_modules" / "other";
        fs::remove_all(cache);
        fs::create_directories(explicitRoot);
        fs::create_directories(sibling);
        std::ofstream(explicitRoot / "existing.txt") << "initial";
        std::ofstream(sibling / "excluded.txt") << "excluded";
        ServiceConfig config;
        config.scanRoots = {root.string(), explicitRoot.string()};
        config.excludedPatterns = {"node_modules"};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;
        ServiceEngine service(config);
        const bool ready = startReviewService(service);
        auto engine = service.safeEngine();
        auto hasPath = [&](const fs::path& path) {
            return engine->indexForPath(path.string()) != UINT32_MAX;
        };
        check(ready && hasPath(explicitRoot / "existing.txt") && !hasPath(sibling / "excluded.txt"),
              "Review: overlapping full scan honors explicit nested root and excludes sibling");
        const auto created = explicitRoot / "created.txt";
        std::ofstream(created) << "new";
        service.queueWatcherEventsForTests({{created.string(), kFSEventStreamEventFlagItemCreated}});
        const bool added = drainReviewMutations(service, root);
        check(added && hasPath(created), "Review: explicit nested root receives create events");
        std::ofstream(created) << "new and longer";
        service.queueWatcherEventsForTests({{created.string(), kFSEventStreamEventFlagItemModified}});
        const bool modified = drainReviewMutations(service, root);
        check(modified && engine->getRecord(engine->indexForPath(created.string())).size == fs::file_size(created),
              "Review: explicit nested root receives metadata updates");
        fs::remove(created);
        service.queueWatcherEventsForTests({{created.string(), kFSEventStreamEventFlagItemRemoved}});
        const bool removed = drainReviewMutations(service, root);
        check(removed && !hasPath(created), "Review: explicit nested root receives removal events");
        service.queueWatcherEventsForTests({
            {(sibling / "excluded.txt").string(), kFSEventStreamEventFlagItemCreated},
            {root.string(), kFSEventStreamEventFlagMustScanSubDirs}
        });
        const bool rescanned = drainReviewMutations(service, root);
        check(rescanned && hasPath(explicitRoot / "existing.txt") && !hasPath(sibling / "excluded.txt"),
              "Review: broad rescan retains explicit nested roots without indexing excluded siblings");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A one-sided rename event must reconcile both parents of a cross-directory move.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_one_sided_rename_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto left = root / "left";
        const auto right = root / "right";
        const auto gitObjects = root / ".git" / "objects" / "ab";
        const auto modules = root / "node_modules" / "pkg";
        const auto appResources = root / "Sample.app" / "Contents" / "Resources";
        const auto deletedTree = root / "deleted-tree" / "nested";
        fs::remove_all(cache);
        fs::create_directories(left);
        fs::create_directories(right);
        fs::create_directories(gitObjects);
        fs::create_directories(modules);
        fs::create_directories(appResources);
        fs::create_directories(deletedTree);
        std::ofstream(left / "before.txt") << "move";
        fs::create_hard_link(left / "before.txt", left / "still-linked.txt");
        std::ofstream(gitObjects / "existing-git-object") << "git";
        std::ofstream(modules / "existing-module") << "module";
        std::ofstream(appResources / "existing-app-resource") << "app";
        std::ofstream(deletedTree / "stale-child.txt") << "remove with parent";

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;
        config.excludedPatterns = {"node_modules"};

        ServiceEngine service(config);
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) { dispatch_semaphore_signal(started); });
        const bool scanDone = dispatch_semaphore_wait(
            started, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        dispatch_release(started);
        const auto startupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < startupDeadline &&
               (!service.startupCompletedForTests() || service.deferredDrainCountForTests() == 0)) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        }

        fs::rename(left / "before.txt", right / "after.txt");
        const auto reportedNewPath = fs::canonical(right / "after.txt").string();
        service.queueWatcherEventsForTests({
            {reportedNewPath, kFSEventStreamEventFlagItemRenamed}
        });
        std::atomic<bool> drained{false};
        service.removeSubtree((root / "zz-barrier-not-a-file").string(), [&](uint32_t) {
            drained.store(true, std::memory_order_release);
        });
        const bool barrier = waitForMainFlag(drained, 20);
        const bool oldGone = !engineHasFileName(service, "before", "before.txt");
        const bool newFound = engineHasFileName(service, "after", "after.txt");
        const bool hardLinkRemains = engineHasFileName(service, "still-linked", "still-linked.txt");
        size_t movedPathCopies = 0;
        if (auto engine = service.safeEngine()) {
            for (const auto& record : engine->exportRecords()) {
                if (record.name == "after.txt") ++movedPathCopies;
            }
        }
        service.queueWatcherEventsForTests({
            {(right / "after.txt").string(), kFSEventStreamEventFlagItemRemoved}
        });
        std::atomic<bool> staleRemovalDrained{false};
        service.removeSubtree((root / "zz-second-barrier-not-a-file").string(), [&](uint32_t) {
            staleRemovalDrained.store(true, std::memory_order_release);
        });
        const bool staleRemovalBarrier = waitForMainFlag(staleRemovalDrained, 20);
        const bool survivesStaleRemoval = engineHasFileName(service, "after", "after.txt");
        check(scanDone && service.startupCompletedForTests() && barrier && oldGone && newFound &&
              hardLinkRemains && movedPathCopies == 1 &&
              staleRemovalBarrier && survivesStaleRemoval,
              "Review: one-sided rename maps path aliases and preserves other hard links");

        std::ofstream(gitObjects / "new-git-object") << "git";
        std::ofstream(modules / "new-module") << "module";
        std::ofstream(appResources / "new-app-resource") << "app";
        service.queueWatcherEventsForTests({
            {(gitObjects / "new-git-object").string(), kFSEventStreamEventFlagItemCreated},
            {(modules / "new-module").string(), kFSEventStreamEventFlagItemCreated},
            {(appResources / "new-app-resource").string(), kFSEventStreamEventFlagItemCreated}
        });
        std::atomic<bool> excludedBarrierDone{false};
        service.removeSubtree((root / "zz-exclusion-barrier").string(), [&](uint32_t) {
            excludedBarrierDone.store(true, std::memory_order_release);
        });
        const bool excludedBarrier = waitForMainFlag(excludedBarrierDone, 20);
        const bool gitStayedExcluded = !engineHasFileName(service, "new-git-object", "new-git-object");
        const bool modulesStayedExcluded = !engineHasFileName(service, "new-module", "new-module");
        const bool appStayedExcluded = !engineHasFileName(service, "new-app-resource", "new-app-resource");
        check(excludedBarrier && gitStayedExcluded && modulesStayedExcluded && appStayedExcluded,
              "Review: direct events cannot index hidden, excluded, or app bundle descendants");

        fs::remove_all(root / "deleted-tree");
        service.queueWatcherEventsForTests({
            {(root / "deleted-tree").string(), kFSEventStreamEventFlagItemRemoved}
        });
        std::atomic<bool> directoryRemovalBarrierDone{false};
        service.removeSubtree((root / "zz-directory-removal-barrier").string(), [&](uint32_t) {
            directoryRemovalBarrierDone.store(true, std::memory_order_release);
        });
        const bool directoryRemovalBarrier = waitForMainFlag(directoryRemovalBarrierDone, 20);
        const bool deletedChildGone = !engineHasFileName(service, "stale-child", "stale-child.txt");
        check(directoryRemovalBarrier && deletedChildGone,
              "Review: removing a directory reconciles its indexed descendants");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A rename followed by removal during a scan must leave the published index
    // consistent with disk after deferred work drains.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_deferred_order_" + std::to_string(getpid()));
        const auto root = cache / "files";
        const auto missing = cache / "missing-root";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "old-name.txt") << "keep";
        for (int i = 0; i < 2500; ++i) {
            std::ofstream(root / ("pad-" + std::to_string(i) + ".txt")) << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string(), missing.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(done);
        });
        check(service.isScanning(), "Review: deferred-order scan owns the index");
        fs::rename(root / "old-name.txt", root / "new-name.txt");
        service.refreshRenamedPath((root / "old-name.txt").string(),
                                   (root / "new-name.txt").string());
        fs::remove(root / "new-name.txt");
        service.queueWatcherEventsForTests({
            {(root / "new-name.txt").string(), kFSEventStreamEventFlagItemRemoved}
        });
        std::atomic<bool> drained{false};
        service.removeSubtree((root / "zz-barrier-not-a-file").string(), [&](uint32_t) {
            drained.store(true, std::memory_order_release);
        });
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);
        const bool barrier = waitForMainFlag(drained, 20);
        const bool oldGone = !engineHasFileName(service, "old-name", "old-name.txt");
        const bool newGone = !engineHasFileName(service, "new-name", "new-name.txt");
        check(completed && barrier && oldGone && newGone,
              "Review: deferred rename runs before a later removal event");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A removal queued for the generation being scanned must not delete that
    // path from the index a rebuild publishes.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_stale_events_rebuild_" + std::to_string(getpid()));
        const auto root = cache / "files";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "keep.txt") << "keep";
        for (int i = 0; i < 2500; ++i) {
            std::ofstream(root / ("pad-" + std::to_string(i) + ".txt")) << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        std::atomic<bool> armed{false};
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.onScanProgress = [&](uint64_t, uint64_t) {
            bool expected = false;
            if (!armed.compare_exchange_strong(expected, true)) return;
            service.queueWatcherEventsForTests({
                {(root / "keep.txt").string(), kFSEventStreamEventFlagItemRemoved}
            });
            service.rebuildIndex([&](uint32_t, bool) {
                dispatch_semaphore_signal(done);
            });
        };
        service.startFullScan([&](uint32_t, bool) {});
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);
        bool kept = false;
        for (int attempt = 0; attempt < 40 && !kept; ++attempt) {
            kept = engineHasFileName(service, "keep", "keep.txt");
            if (!kept) {
                dispatch_semaphore_t pause = dispatch_semaphore_create(0);
                dispatch_semaphore_wait(pause, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC));
                dispatch_release(pause);
            }
        }
        const bool staleBarrier = drainReviewMutations(service, root);
        check(completed && staleBarrier && armed.load(std::memory_order_acquire) && kept &&
              fs::exists(root / "keep.txt"),
              "Review: events queued before rebuild are not applied to the new index");
        check(staleBarrier && service.directEventApplyCountForTests() == 0,
              "Review: rebuild discards old events before even a no-op upsert can run");
        service.shutdown();
        fs::remove_all(cache);
    }

    // Events already removed from the shared deferred queue must not delete
    // files a later background full replacement just loaded. Rebuild bumps
    // the lifecycle generation; this path keeps that generation.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_stale_events_replace_" + std::to_string(getpid()));
        const auto root = cache / "files";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "keep.txt") << "keep";

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(started);
        });
        const bool scanDone = dispatch_semaphore_wait(
            started, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        dispatch_release(started);
        const auto startupDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < startupDeadline &&
               (!service.startupCompletedForTests() ||
                service.deferredDrainCountForTests() == 0)) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        }
        const bool startupDone = service.startupCompletedForTests() &&
            service.deferredDrainCountForTests() > 0;
        check(scanDone && startupDone,
              "Review: replacement race starts from a published index");

        service.publishFreshScanOnNextDeferredDrainForTests();
        service.queueWatcherEventsForTests({
            {(root / "keep.txt").string(), kFSEventStreamEventFlagItemRemoved}
        });
        std::atomic<bool> staleDrained{false};
        service.removeSubtree((root / "zz-barrier-not-a-file").string(), [&](uint32_t) {
            staleDrained.store(true, std::memory_order_release);
        });
        const bool staleBarrier = waitForMainFlag(staleDrained, 20);
        const bool kept = engineHasFileName(service, "keep", "keep.txt");
        check(staleBarrier && kept && fs::exists(root / "keep.txt"),
              "Review: events taken off the deferred queue do not delete a background replacement");
        check(staleBarrier && service.directEventApplyCountForTests() == 0,
              "Review: snapshot replacement discards old events before application");

        fs::remove(root / "keep.txt");
        service.queueWatcherEventsForTests({
            {(root / "keep.txt").string(), kFSEventStreamEventFlagItemRemoved}
        });
        std::atomic<bool> freshDrained{false};
        service.removeSubtree((root / "zz-barrier-not-a-file").string(), [&](uint32_t) {
            freshDrained.store(true, std::memory_order_release);
        });
        const bool freshBarrier = waitForMainFlag(freshDrained, 20);
        check(freshBarrier && !engineHasFileName(service, "keep", "keep.txt"),
              "Review: an event queued after replacement still updates the new index");
        check(freshBarrier && service.directEventApplyCountForTests() == 1,
              "Review: application probe observes a fresh event after replacement");
        service.shutdown();
        fs::remove_all(cache);
    }

    // A full scan publishes a new engine without retiring the lifecycle
    // generation. Events queued while that scan owns the index must not
    // delete files the scan just recorded, and a watcher started from "now"
    // must not suppress replay from the scan's event id.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_scan_publish_events_" + std::to_string(getpid()));
        const auto root = cache / "files";
        fs::remove_all(cache);
        fs::create_directories(root);
        std::ofstream(root / "keep.txt") << "keep";
        for (int i = 0; i < 2500; ++i) {
            std::ofstream(root / ("pad-" + std::to_string(i) + ".txt")) << "p";
        }

        ServiceConfig config;
        config.scanRoot = root.string();
        config.scanRoots = {root.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = true;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        auto waitUntilReady = [&](uint64_t previousDrains) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < deadline) {
                if (service.startupCompletedForTests() &&
                    service.deferredDrainCountForTests() > previousDrains) {
                    return true;
                }
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
            }
            return service.startupCompletedForTests() &&
                service.deferredDrainCountForTests() > previousDrains;
        };

        dispatch_semaphore_t firstDone = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(firstDone);
        });
        const bool firstScan = dispatch_semaphore_wait(
            firstDone, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;
        dispatch_release(firstDone);
        const bool firstReady = waitUntilReady(0);
        check(firstScan && firstReady && service.isMonitoring(),
              "Review: full scan starts live monitoring");
        const auto applicationsBeforeScan = service.directEventApplyCountForTests();

        std::atomic<bool> attempted{false};
        std::atomic<bool> monitoringDuringScan{true};
        service.onScanProgress = [&](uint64_t, uint64_t) {
            bool expected = false;
            if (!attempted.compare_exchange_strong(expected, true)) return;
            service.attemptVolumeMonitoringForTests();
            monitoringDuringScan.store(service.isMonitoring(), std::memory_order_release);
            service.queueWatcherEventsForTests({
                {(root / "keep.txt").string(), kFSEventStreamEventFlagItemRemoved}
            });
        };
        service.armVolumeMonitoringBeforeReplayForTests();
        const uint64_t drainsBeforeSecond = service.deferredDrainCountForTests();
        dispatch_semaphore_t secondDone = dispatch_semaphore_create(0);
        service.startFullScan([&](uint32_t, bool) {
            dispatch_semaphore_signal(secondDone);
        });
        const bool secondScan = dispatch_semaphore_wait(
            secondDone, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;
        dispatch_release(secondDone);
        const bool secondReady = waitUntilReady(drainsBeforeSecond);
        std::atomic<bool> drained{false};
        service.removeSubtree((root / "zz-barrier-not-a-file").string(), [&](uint32_t) {
            drained.store(true, std::memory_order_release);
        });
        const bool barrier = waitForMainFlag(drained, 20);
        const bool kept = engineHasFileName(service, "keep", "keep.txt");
        const uint64_t anchor = service.monitoringAnchorForTests();
        check(secondScan && secondReady && attempted.load(std::memory_order_acquire) &&
              !monitoringDuringScan.load(std::memory_order_acquire),
              "Review: a volume notification does not start monitoring during a full scan");
        check(barrier && kept && fs::exists(root / "keep.txt"),
              "Review: events queued during a full scan do not delete the published scan");
        check(barrier && service.directEventApplyCountForTests() == applicationsBeforeScan,
              "Review: full scan retires old snapshot events before application");
        check(service.isMonitoring() && anchor != 0 &&
              anchor != kFSEventStreamEventIdSinceNow,
              "Review: full scan replay replaces a watcher that started from now");
        service.shutdown();
        fs::remove_all(cache);
    }

    // An incomplete first scan must report failure without constructing a
    // persistence layer around a missing engine or writing an empty index.
    {
        const auto cache = fs::temp_directory_path() /
            ("maceverything_incomplete_startup_" + std::to_string(getpid()));
        const auto missing = cache / "unmounted-root";
        fs::remove_all(cache);
        fs::create_directories(cache);

        ServiceConfig config;
        config.scanRoot = missing.string();
        config.scanRoots = {missing.string()};
        config.cachePath = cache.string();
        config.realtimeMonitoring = false;
        config.contentIndexingEnabled = false;
        config.automaticMaintenanceEnabled = false;

        ServiceEngine service(config);
        auto initialEngine = service.safeEngine();
        std::atomic<bool> startupFailed{false};
        std::atomic<bool> completionCalled{false};
        std::atomic<bool> reportedSuccess{false};
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        service.onStartupFailed = [&](const std::string&) {
            startupFailed.store(true, std::memory_order_release);
        };
        service.startIncremental([&](uint32_t count, bool didFullScan) {
            completionCalled.store(true, std::memory_order_release);
            reportedSuccess.store(count > 0 || didFullScan, std::memory_order_release);
            dispatch_semaphore_signal(done);
        });
        const bool completed = dispatch_semaphore_wait(
            done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0;
        dispatch_release(done);

        check(completed && completionCalled.load(std::memory_order_acquire),
              "Review: incomplete first scan reaches completion callback");
        check(startupFailed.load(std::memory_order_acquire) &&
              !reportedSuccess.load(std::memory_order_acquire) &&
              service.safeEngine() == initialEngine,
              "Review: incomplete first scan reports failure without replacing the engine");
        check(!fs::exists(cache / "index.v6"),
              "Review: incomplete first scan does not write an empty v6 index");
        service.shutdown();
        fs::remove_all(cache);
    }

    // Filename trigrams must remain usable when path acceleration is disabled.
    {
        SearchEngineOptions options;
        options.enablePathTrigramIndex = false;
        SearchEngine engine(options);
        std::vector<FileRecord> records;
        for (int i = 0; i < 500; ++i) {
            records.push_back({"generic_" + std::to_string(i) + ".dat", "/test", 1, 10, 100});
        }
        for (int i = 0; i < 8; ++i) {
            records.push_back({"xqztarget_" + std::to_string(i) + ".txt", "/test", 1, 10, 100});
        }
        engine.loadRecords(std::move(records));
        QueryTimingInfo timing;
        auto results = engine.queryAdvanced("xqztarget", 100, true, timing);
        check(results.size() == 8, "Review: name query works without path trigram index");
        check(timing.usedTrigram, "Review: name trigram is used without path acceleration");
    }

    // A completed rewrite may acknowledge only requests that existed before it
    // started. A later WAL failure must remain pending for the next flush.
    {
        SearchEngine engine;
        engine.loadRecords({{"base.txt", "/tmp", 1, 10, 100}});
        engine.attachWAL(std::make_shared<IndexWAL>()); // unopened: append fails deterministically
        engine.addRecord({"first.txt", "/tmp", 1, 10, 101});
        uint64_t firstGeneration = engine.fullRewriteGeneration();
        engine.addRecord({"second.txt", "/tmp", 1, 10, 102});
        uint64_t secondGeneration = engine.fullRewriteGeneration();
        engine.acknowledgeFullRewrite(firstGeneration);
        check(secondGeneration > firstGeneration && engine.needsFullRewrite(),
              "Review: newer WAL failure survives an older rewrite acknowledgement");
        engine.acknowledgeFullRewrite(secondGeneration);
        check(!engine.needsFullRewrite(),
              "Review: latest rewrite generation can be acknowledged");
    }

    // Each AND term may be satisfied by either the filename or its directory path.
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        for (int i = 0; i < 1000; ++i) {
            records.push_back({"generic_" + std::to_string(i) + ".dat", "/noise", 1, 10, 100});
        }
        records.push_back({"report_2024_archive.txt", "/archive", 1, 10, 100});
        records.push_back({"report.pdf", "/Users/test/2024", 1, 10, 100});
        engine.loadRecords(std::move(records));
        QueryTimingInfo timing;
        auto results = engine.queryAdvanced("report 2024", 100, true, timing);
        bool foundCrossField = false;
        for (uint32_t idx : results) {
            auto record = engine.getRecord(idx);
            if (record.name == "report.pdf" && record.path == "/Users/test/2024") {
                foundCrossField = true;
            }
        }
        check(foundCrossField, "Review: multi-term AND unions filename and path candidates per term");
    }

    // An oversized posting list must invalidate the whole multi-term accelerator.
    // A pinyin posting for only the best term is not a complete AND candidate set.
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        for (int i = 0; i < 200; ++i) {
            records.push_back({"log_noise_" + std::to_string(i) + ".txt", "/tmp", 1, 10, 100});
        }
        for (int i = 0; i < 800; ++i) {
            records.push_back({"other_" + std::to_string(i) + ".txt", "/tmp", 1, 10, 100});
        }
        records.push_back({"zywj-log-target.txt", "/tmp", 1, 10, 100});
        records.push_back({"重要文件.txt", "/tmp", 1, 10, 100});
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.queryAdvanced("zywj log", 100, true, timing);
        bool foundLiteralMatch = false;
        for (uint32_t idx : results) {
            if (engine.getRecord(idx).name == "zywj-log-target.txt") {
                foundLiteralMatch = true;
            }
        }
        check(foundLiteralMatch,
              "Review: oversized multi-term candidates fall back without pinyin takeover");
    }

    // A wildcard gap belongs to the segment before it when matching right-to-left.
    {
        SearchEngine engine;
        engine.loadRecords({{"bin-tool", "/Users/x/usr/y/local", 1, 10, 100}});
        auto results = engine.query("/usr/*/local/bin");
        check(results.size() == 1, "Review: structured wildcard permits non-adjacent path components");
    }

    // Mutation lookups and loaded path dictionaries must share Unicode lowering.
    {
        const std::string upperDir = "/Users/\xC3\x89mile";
        const std::string lowerFile = "/Users/\xC3\xA9mile/report.pdf";
        SearchEngine engine;
        engine.loadRecords({{"report.pdf", upperDir, 1, 10, 100}});
        FileRecord updated{"report.pdf", upperDir, 1, 99, 200};
        engine.updateByPath(lowerFile, std::move(updated));
        check(engine.liveRecordCount() == 1, "Review: Unicode path update replaces existing record");
        check(engine.removeByPath(lowerFile), "Review: Unicode-lowercase path removes existing record");
        check(engine.liveRecordCount() == 0, "Review: Unicode path removal leaves no live duplicate");
    }

    // A compaction generation mismatch must prevent stale indices from being resolved.
    {
        SearchEngine engine;
        engine.loadRecords({{"old.txt", "/tmp", 1, 10, 100},
                            {"keep.txt", "/tmp", 1, 10, 100}});
        std::vector<uint32_t> stale{1};
        uint64_t generation = engine.compactionGeneration();
        engine.removeByPath("/tmp/old.txt");
        engine.compactRecords();
        bool visited = false;
        bool stable = engine.forEachRecordWithPathIfGeneration(
            stale, generation, [&](uint32_t, const FileRecord&, const std::string&) { visited = true; });
        check(!stable && !visited, "Review: stale result indices are rejected after compaction");
    }

    // Content readers can identify the entire cross-index remapping interval.
    {
        ContentIndex index;
        uint64_t before = index.mappingGeneration();
        index.beginFileIndexRemap();
        uint64_t during = index.mappingGeneration();
        index.endFileIndexRemap();
        uint64_t after = index.mappingGeneration();
        check((before & 1U) == 0 && (during & 1U) == 1 && after == before + 2,
              "Review: content mapping generation brackets remapping");

        index.beginFileIndexRemap();
        std::atomic<bool> sawRemap{false};
        std::optional<uint64_t> retry;
        std::thread reader([&] {
            retry = index.waitForStableMapping([&] {
                sawRemap.store(true);
                return false;
            });
        });
        while (!sawRemap.load()) std::this_thread::yield();
        index.endFileIndexRemap();
        reader.join();
        check(retry == index.mappingGeneration(),
              "Review: a content query waits for a short remap and gets the new stable generation");
        index.beginFileIndexRemap();
        std::thread busy([&] { retry = index.waitForStableMapping({}); });
        busy.join();
        index.endFileIndexRemap();
        check(!retry.has_value(), "Review: a remap timeout reports busy separately from successful results");

        auto tmpDir = fs::temp_directory_path() /
            ("maceverything_remap_guard_" + std::to_string(getpid()));
        fs::create_directories(tmpDir);
        auto path = (tmpDir / "guard.txt").string();
        { std::ofstream out(path); out << "generation guard content"; }
        index.setExtensions({"txt"});
        index.beginFileIndexRemap();
        auto update = index.indexFile(7, path);
        index.endFileIndexRemap();
        check(update == ContentIndexUpdate::Unchanged && index.indexedFileCount() == 0,
              "Review: content mutation is rejected while file indices are remapping");
        fs::remove_all(tmpDir);
    }

    // File-index mutations hold a lease that prevents compaction/remapping from
    // changing the numeric identity between path lookup and content mutation.
    {
        ContentIndex index;
        auto lease = index.acquireFileIndexMappingLease();
        bool remapEntered = true;
        std::thread remapper([&] {
            remapEntered = index.tryBeginFileIndexRemap();
            if (remapEntered) index.endFileIndexRemap();
        });
        remapper.join();
        check(!remapEntered,
              "Review: mapping lease blocks cross-index remapping");
        lease.unlock();
        check(index.tryBeginFileIndexRemap(),
              "Review: remapping resumes after mapping lease release");
        index.endFileIndexRemap();
    }

    // V6 Phase 1 has no extension index yet, so ext: must use the linear fallback.
    {
        auto tmpDir = fs::temp_directory_path() /
            ("maceverything_v6_review_" + std::to_string(getpid()));
        fs::remove_all(tmpDir);
        fs::create_directories(tmpDir);
        auto v6Path = (tmpDir / "index.v6").string();

        auto source = std::make_shared<SearchEngine>();
        std::vector<FileRecord> records;
        for (int i = 0; i < 50; ++i) {
            records.push_back({"report_" + std::to_string(i) + ".csv", "/new", 1, 10, 100});
        }
        source->loadRecords(std::move(records));
        FlatIndexWriter writer(v6Path);
        IndexMetadata metadata;
        metadata.lastEventId = 1;
        check(writer.fullRewrite(*source, metadata), "Review: wrote V6 fixture");

        auto loaded = std::make_shared<SearchEngine>();
        std::vector<FileRecord> oldRecords;
        for (int i = 0; i < 30; ++i) {
            oldRecords.push_back({"old_" + std::to_string(i) + ".dat", "/old", 1, 10, 100});
        }
        loaded->loadRecords(std::move(oldRecords));
        FlatIndexWriter reader(v6Path);
        IndexMetadata loadedMetadata;
        check(reader.load(*loaded, &loadedMetadata), "Review: loaded V6 fixture into reused engine");
        check(loaded->isPhase2Pending(), "Review: V6 secondary indexes are pending");

        QueryTimingInfo timing;
        auto pendingResults = loaded->queryAdvanced("ext:csv", 100, true, timing);
        check(pendingResults.size() == 50,
              "Review: ext filter falls back correctly while Phase 2 is pending");
        fs::remove_all(tmpDir);
    }

    // A false-positive trigram candidate before a real match must not consume maxResults.
    {
        auto tmpDir = fs::temp_directory_path() /
            ("maceverything_verified_content_" + std::to_string(getpid()));
        fs::remove_all(tmpDir);
        fs::create_directories(tmpDir);
        std::vector<std::string> paths = {
            (tmpDir / "false.txt").string(),
            (tmpDir / "real.txt").string(),
        };
        { std::ofstream out(paths[0]); out << "abaXbab"; }
        { std::ofstream out(paths[1]); out << "contains abab here"; }

        ContentIndex index;
        index.setExtensions({"txt"});
        index.indexFile(0, paths[0]);
        index.indexFile(1, paths[1]);
        std::atomic<bool> receivedStablePath{false};
        auto resolver = [&](uint32_t idx, std::string& path) {
            if (idx >= paths.size()) return false;
            if (path == paths[idx]) {
                receivedStablePath.store(true, std::memory_order_relaxed);
            }
            path = paths[idx];
            return true;
        };
        auto matches = index.query("abab", 1, resolver);
        check(matches.size() == 1 && matches[0].fileIndex == 1,
              "Review: content limit counts verified matches only");
        check(!matches.empty() && !matches[0].snippet.empty(),
              "Review: verified content match includes snippet");
        check(receivedStablePath.load(std::memory_order_relaxed),
              "Review: content verification receives a path snapshot, not a remapped index lookup");
        fs::remove_all(tmpDir);
    }

    // Verification must honor the configured index size, not stop at the 1 MiB default.
    {
        auto tmpDir = fs::temp_directory_path() /
            ("maceverything_large_content_" + std::to_string(getpid()));
        fs::remove_all(tmpDir);
        fs::create_directories(tmpDir);
        auto path = (tmpDir / "large.txt").string();
        constexpr size_t kMatchOffset = 1024 * 1024 + 128 * 1024;
        {
            std::ofstream out(path, std::ios::binary);
            std::string padding(kMatchOffset, 'a');
            out.write(padding.data(), static_cast<std::streamsize>(padding.size()));
            out << "needle_beyond_one_mib";
        }

        ContentIndex index;
        index.setExtensions({"txt"});
        index.setMaxFileSize(2 * 1024 * 1024);
        check(index.indexFile(0, path) == ContentIndexUpdate::Upserted,
              "Review: large content fixture is indexed");
        auto matches = index.query("needle_beyond_one_mib", 1,
            [&](uint32_t idx, std::string& resolved) {
                if (idx != 0) return false;
                resolved = path;
                return true;
            });
        check(matches.size() == 1 && matches[0].matchOffset == kMatchOffset,
              "Review: content verification honors configured max file size");
        fs::remove_all(tmpDir);
    }

    std::cout << "\n";

    // A directory with no indexed children must not dereference a missing
    // lowerPathLookup_ entry in DIR_LIST mode.
    {
        SearchEngine engine;
        engine.loadRecords({{"Dir", "/review_parent", 2, 0, 100}});
        auto results = engine.query("/review_parent/Dir/*", 100, false);
        check(results.empty(), "Review: DIR_LIST missing child path returns empty safely");
    }

    // Content persistence resolves stable paths to the current runtime index.
    {
        auto tmpDir = fs::temp_directory_path() /
            ("maceverything_content_identity_" + std::to_string(getpid()));
        fs::remove_all(tmpDir);
        fs::create_directories(tmpDir);
        auto filePath = (tmpDir / "identity.txt").string();
        { std::ofstream out(filePath); out << "stable path identity"; }
        auto basePath = (tmpDir / "content.bin").string();

        ContentIndex saved;
        saved.setExtensions({"txt"});
        check(saved.indexFile(5, filePath) == ContentIndexUpdate::Upserted,
              "Review: content identity fixture indexed");
        check(saved.saveToFile(basePath), "Review: path-keyed content base saved");

        ContentIndex loaded;
        check(loaded.loadFromFile(basePath, [&](const std::string& path) {
                  return path == filePath ? uint32_t{42} : UINT32_MAX;
              }), "Review: path-keyed content base loaded");
        ContentFileInfo info;
        check(loaded.getFileInfo(42, info) && info.fullPath == filePath,
              "Review: content path resolves to remapped runtime index");
        fs::remove_all(tmpDir);
    }
}
