#pragma once
// Part 7f: ContentIndex basic tests

static void runContentIndexTests() {
    std::cout << "═══ Part 7f: ContentIndex Basic Tests ═══\n\n";

    // Test trigram extraction
    auto trigrams = ContentIndex::extractTrigrams("hello world");
    check(!trigrams.empty(), "ContentIndex: extractTrigrams returns non-empty for 'hello world'");
    check(trigrams.size() == 9, "ContentIndex: 'hello world' has 9 unique trigrams");

    // Test short string
    auto shortTri = ContentIndex::extractTrigrams("ab");
    check(shortTri.empty(), "ContentIndex: extractTrigrams empty for string < 3 chars");

    // Test binary file detection
    std::string tmpDir = "/tmp/maceverything_ci_test_" + std::to_string(getpid());
    fs::create_directories(tmpDir);

    // Short queries verify indexed files only; scope filters precede limits.
    {
        ContentIndex index;
        std::ofstream(tmpDir + "/short-a.txt") << "12 a";
        std::ofstream(tmpDir + "/short-b.txt") << "12 ab";
        std::ofstream(tmpDir + "/unindexed.txt") << "12 ab";
        index.indexFile(1, tmpDir + "/short-a.txt");
        index.indexFile(2, tmpDir + "/short-b.txt");
        auto allow = [](uint32_t, std::string&) { return true; };
        for (const auto& keyword : {"1", "12", "a", "ab"}) {
            check(!index.query(keyword, 10, allow).empty(), "ContentIndex: short numeric and letter queries return matches");
        }
        check(index.query("12", 10, allow).size() == 2, "ContentIndex: short search visits only indexed files");
        auto matches = index.query("12", 1, [](uint32_t id, std::string&) { return id == 2; });
        check(matches.size() == 1 && matches[0].fileIndex == 2, "ContentIndex: short search filters before result cap");
        check(index.query("12", 10, allow, [] { return true; }).empty(), "ContentIndex: short search is cancellable");
        std::atomic<size_t> visited{0};
        auto absent = index.query("99", 10, [&](uint32_t, std::string&) {
            visited.fetch_add(1, std::memory_order_relaxed);
            return false;
        });
        check(absent.empty() && visited.load(std::memory_order_relaxed) == 0,
              "ContentIndex: absent short keys do not reach file verification");
        std::ofstream(tmpDir + "/tiny.txt") << "12";
        index.indexFile(3, tmpDir + "/tiny.txt");
        check(index.query("1", 10, allow).size() == 3 && index.query("12", 10, allow).size() == 3,
              "ContentIndex: short search includes files too short to have a trigram");
        check(index.query("", 10, allow).empty(), "ContentIndex: empty query stays empty");
        uint32_t offset = 0;
        check(ContentIndex::generateSnippet(tmpDir + "/short-a.txt", "12", offset, 80, 1024, true,
            [] { return true; }).empty(), "ContentIndex: verification cancels before reading a chunk");
    }

    {
        ContentIndex index;
        for (uint32_t id = 0; id < 5; ++id) {
            const auto path = tmpDir + "/cancel-" + std::to_string(id) + ".txt";
            std::ofstream(path) << "marker 12";
            index.indexFile(id, path);
        }
        std::atomic<bool> cancelled{false};
        auto hits = index.query("12", 10, [&](uint32_t id, std::string&) {
            if (id != 4) return true;
            cancelled.store(true);
            return false;
        }, [&] { return cancelled.load(); });
        check(cancelled.load() && hits.empty(),
              "ContentIndex: cancellation discards matches from previously verified batches");
    }

    {
        ContentIndex index;
        const auto file = tmpDir + "/recover.txt";
        const auto restartBase = tmpDir + "/recover-after-failure.bin";
        std::ofstream(file) << "old marker";
        index.indexFile(0, file, 42);
        ContentFileInfo before;
        check(index.getFileInfo(0, before), "ContentIndex: read failure fixture has verified metadata");
        const auto previousWriteTime = fs::last_write_time(file);
        std::ofstream(file) << "new text with recovery marker";
        fs::last_write_time(file, previousWriteTime);
        index.setFileReaderForTests([](char* data, size_t size, FILE* handle) {
            return fread(data, 1, size / 2, handle);
        });
        ContentFileInfo after;
        check(index.indexFile(0, file, 42, nullptr, true) == ContentIndexUpdate::Upserted &&
              index.getFileInfo(0, after) && after.needsRead && after.trigrams == before.trigrams &&
              after.lastChangeTime.tv_sec == before.lastChangeTime.tv_sec &&
              after.lastChangeTime.tv_nsec == before.lastChangeTime.tv_nsec,
              "ContentIndex: short read preserves postings and marks the cached timestamp unverified");
        check(index.indexFile(0, file, 42) == ContentIndexUpdate::Unchanged &&
              index.saveToFile(restartBase),
              "ContentIndex: repeated short reads leave the pending retry in the base snapshot");
        ContentIndex restarted;
        const timespec unavailable{};
        check(restarted.loadFromFile(restartBase) &&
              restarted.indexFile(0, file, 42, &unavailable) == ContentIndexUpdate::Upserted &&
              restarted.query("recovery", 1, [](uint32_t, std::string&) { return true; }).size() == 1,
              "ContentIndex: a saved retry survives restart with unchanged mtime and no ctime observation");
        index.setFileReaderForTests(nullptr);
        check(index.indexFile(0, file, 42) == ContentIndexUpdate::Upserted &&
              index.query("recovery", 1, [](uint32_t, std::string&) { return true; }).size() == 1,
              "ContentIndex: a failed read is retried even when timestamps do not force a reread");

        restarted.setFileReaderForTests([](char*, size_t, FILE*) -> size_t { return 0; });
        check(restarted.indexFile(0, file, 42, nullptr, true) == ContentIndexUpdate::Upserted,
              "ContentIndex: a later failure marks a previously verified file for retry again");
        restarted.setFileReaderForTests(nullptr);
        check(restarted.indexFile(0, file, 42) == ContentIndexUpdate::Upserted &&
              restarted.getFileInfo(0, after) && !after.needsRead && after.cachedModTime() == 42,
              "ContentIndex: verifying identical contents clears the persisted retry");
    }

    {
        ContentIndex index;
        const auto file = tmpDir + "/case-fold.txt";
        const auto allow = [](uint32_t, std::string&) { return true; };
        std::ofstream(file) << std::string(64 * 1024 - 4, 'x') << "Straße ΟΣ";
        index.indexFile(0, file);
        auto hits = index.query("STRASSE", 1, allow);
        check(hits.size() == 1 && hits.front().matchOffset == 64 * 1024 - 4 &&
              index.query("οσ", 1, allow).size() == 1,
              "ContentIndex: folded postings find sharp s and Greek sigma");
        std::ofstream(file) << "ﬁ İ";
        index.indexFile(0, file);
        check(index.query("fi", 1, allow).size() == 1 && index.query("i", 1, allow).empty() &&
              index.query("i\xcc\x87", 1, allow).size() == 1,
              "ContentIndex: full folding matches complete ligatures and dotted I");
    }

    {
        ContentIndex index;
        const auto file = tmpDir + "/utf8-window.txt";
        constexpr size_t chunkSize = 64 * 1024;
        auto allow = [](uint32_t, std::string&) { return true; };
        // Exercise a split UTF-8 scalar both before a match and at the match.
        for (size_t prefixLength : {chunkSize - 3, chunkSize - 2, chunkSize - 1}) {
            const std::string prefix(prefixLength, 'x');
            std::ofstream(file) << prefix << "中 café 12";
            index.indexFile(1, file);
            auto matches = index.query("é", 1, allow);
            check(matches.size() == 1 && matches.front().matchOffset == prefixLength + 7 &&
                  matches.front().snippet.find("café") != std::string::npos,
                  "ContentIndex: short Unicode query survives an adjacent split code point");
        }

        const std::string decomposed = "e\xcc\x81";
        std::ofstream(file) << std::string(chunkSize - 1, 'x') << decomposed << " end";
        index.indexFile(1, file);
        auto matches = index.query("é", 1, allow);
        check(matches.size() == 1 && matches.front().matchOffset == chunkSize - 1 &&
              matches.front().snippet.find(decomposed) != std::string::npos,
              "ContentIndex: composed short query matches a decomposed sequence across windows");

        // Snippet byte bounds may themselves fall inside a code point.
        std::ofstream(file) << "中é中";
        uint32_t offset = 0;
        auto snippet = ContentIndex::generateSnippet(file, "é", offset, 1);
        check(snippet == "中é中" && offset == 3,
              "ContentIndex: snippets preserve UTF-8 code points at both ends");
    }

    {
        ContentIndex index;
        const auto file = tmpDir + "/joint-priority.txt";
        std::ofstream(file) << "jointprioritytoken";
        // Give the preferred candidate an ID beyond a complete verification batch.
        for (uint32_t id = 0; id < 40; ++id) {
            index.indexFile(id, file);
        }
        const auto preferred = tmpDir + "/jointprioritytoken.txt";
        std::ofstream(preferred) << "jointprioritytoken";
        index.indexFile(100, preferred);
        auto matches = index.query("jointprioritytoken", 1,
            [](uint32_t, std::string&) { return true; }, {},
            [](uint32_t fileIndex) { return fileIndex == 100; });
        check(matches.size() == 1 && matches.front().fileIndex == 100,
              "ContentIndex: joint matches rank before contents-only matches before truncation");
    }

    {
        ContentIndex index;
        const auto path = tmpDir + "/missing-ctime.txt";
        std::ofstream(path) << "zerotimestampmarker";
        index.indexFile(0, path, 42);
        ContentFileInfo info;
        const auto base = tmpDir + "/ctime.bin";
        const auto wal = tmpDir + "/ctime.wal";
        check(index.getFileInfo(0, info) && info.lastChangeTime.tv_sec != 0 && index.saveToFile(base),
              "ContentIndex: save a verified change time to the base cache");
        {
            ContentIndexWAL writer;
            check(writer.open(wal) &&
                  writer.appendAdd(0, path, info.contentHash, info.trigrams, 42, info.lastChangeTime),
                  "ContentIndex: log a verified change time in the WAL");
        }
        std::filesystem::remove(path);
        const timespec unavailable{};
        check(index.indexFile(0, path, 42, &unavailable) == ContentIndexUpdate::Unchanged &&
              index.isFileIndexed(0),
              "ContentIndex: unchanged mtime skips reopening a file when ctime is unavailable");
        ContentIndex restored;
        check(restored.loadFromFile(base) &&
              restored.indexFile(0, path, 42, &info.lastChangeTime) == ContentIndexUpdate::Unchanged &&
              restored.isFileIndexed(0), "ContentIndex: persisted ctime skips reopening a file on the first poll");
        auto replayed = std::make_shared<ContentIndex>();
        ContentIndexPersistence persistence(replayed, base + ".absent", wal);
        check(persistence.load() &&
              replayed->indexFile(0, path, 42, &info.lastChangeTime) == ContentIndexUpdate::Unchanged &&
              replayed->isFileIndexed(0), "ContentIndex: WAL replay preserves ctime before compaction");
    }

    // Defaults must work without visiting the settings page. Extensionless
    // files remain an explicit choice; named text files are allowed by default.
    {
        ContentIndex defaults;
        check(!defaults.getExtensions().empty(), "ContentIndex: useful text defaults are present");
        for (const auto& name : {"note.txt", "note.MD", "config.json", "Makefile", "README", "notes", ".custom"}) {
            std::ofstream(tmpDir + "/" + name) << "searchable default policy text";
        }
        uint32_t index = 100;
        for (const auto& name : {"note.txt", "note.MD", "config.json", "Makefile", "README"}) {
            check(defaults.indexFile(index++, tmpDir + "/" + name) == ContentIndexUpdate::Upserted,
                  "ContentIndex: recommended text type indexes without configuration");
        }
        check(defaults.indexFile(index++, tmpDir + "/notes") == ContentIndexUpdate::Unchanged,
              "ContentIndex: arbitrary extensionless file is excluded by default");
        auto types = defaults.getExtensions();
        types.push_back(ContentIndex::extensionlessToken);
        defaults.setExtensions(types);
        check(defaults.indexFile(index++, tmpDir + "/notes") == ContentIndexUpdate::Upserted,
              "ContentIndex: explicit extensionless setting indexes text");
        check(defaults.indexFile(index++, tmpDir + "/.custom") == ContentIndexUpdate::Upserted,
              "ContentIndex: extensionless dotfile follows explicit setting");
        {
            std::ofstream binary(tmpDir + "/binary-no-extension", std::ios::binary);
            binary.write("abc\0def", 7);
        }
        check(defaults.indexFile(index++, tmpDir + "/binary-no-extension") == ContentIndexUpdate::Unchanged,
              "ContentIndex: binary detection also applies to extensionless files");
        auto metadataFilter = QueryParser::parse("ext:md");
        auto limited = defaults.query("policy", 1,
            [&](uint32_t, std::string& path) {
                FileRecord record;
                record.name = fs::path(path).filename().string();
                record.path = fs::path(path).parent_path().string();
                record.type = 1;
                return SearchEngine::matchesMetadataFilter(*metadataFilter, record);
            });
        check(limited.size() == 1 && limited.front().fileIndex == 101,
              "ContentIndex: metadata filtering happens before the result cap");
        defaults.setMaxFileSize(8);
        check(defaults.indexFile(100, tmpDir + "/note.txt") == ContentIndexUpdate::Removed,
              "ContentIndex: reducing size limit removes an oversized indexed file");

        {
            std::ofstream legacy(tmpDir + "/legacy-empty.bin", std::ios::binary);
            const uint32_t version = 4;
            const uint64_t limit = 1024 * 1024;
            const uint32_t empty = 0;
            legacy.write("MECI", 4);
            legacy.write(reinterpret_cast<const char*>(&version), sizeof(version));
            legacy.write(reinterpret_cast<const char*>(&limit), sizeof(limit));
            legacy.write(reinterpret_cast<const char*>(&empty), sizeof(empty)); // types
            legacy.write(reinterpret_cast<const char*>(&empty), sizeof(empty)); // files
        }
        ContentIndex explicitEmpty;
        explicitEmpty.setExtensions({});
        check(explicitEmpty.saveToFile(tmpDir + "/explicit-empty.bin"), "ContentIndex: explicit empty types save");
        ContentIndex restoredEmpty;
        check(restoredEmpty.loadFromFile(tmpDir + "/explicit-empty.bin") &&
              restoredEmpty.getExtensions().empty(),
              "ContentIndex: deliberately cleared types remain empty after restart");
        check(restoredEmpty.indexFile(700, tmpDir + "/note.txt") == ContentIndexUpdate::Unchanged,
              "ContentIndex: explicitly cleared types do not index text files");
        ContentIndex migrated;
        check(migrated.loadFromFile(tmpDir + "/legacy-empty.bin") && !migrated.getExtensions().empty(),
              "ContentIndex: old empty persisted defaults migrate to recommended types");
        check(defaults.saveToFile(tmpDir + "/configured.bin"), "ContentIndex: configured policy fixture saves");
        ContentIndex restored;
        check(restored.loadFromFile(tmpDir + "/configured.bin"), "ContentIndex: configured policy reloads");
        auto restoredTypes = restored.getExtensions();
        check(std::find(restoredTypes.begin(), restoredTypes.end(), ContentIndex::extensionlessToken) != restoredTypes.end(),
              "ContentIndex: explicit extensionless setting survives restart");
    }

    {
        ContentIndex dotfiles;
        dotfiles.setExtensions({"gitignore", "env", "zshrc"});
        uint32_t index = 800;
        for (const auto& name : {".gitignore", ".env", ".zshrc", "note.gitignore"}) {
            std::ofstream(tmpDir + "/" + name) << "dotfile searchable marker";
            check(dotfiles.indexFile(index++, tmpDir + "/" + name) == ContentIndexUpdate::Upserted,
                  "ContentIndex: selected dotfile types match both dotfiles and suffixes");
        }
        auto filter = QueryParser::parse("ext:gitignore");
        auto hits = dotfiles.query("searchable", 10, [&](uint32_t, std::string& path) {
            FileRecord record{fs::path(path).filename().string(), fs::path(path).parent_path().string(), 1, 10, 1};
            return SearchEngine::matchesMetadataFilter(*filter, record);
        });
        check(hits.size() == 2, "ContentIndex: dotfile indexing agrees with extension filtering");
    }

    // Content search uses the same metadata predicate as filename search.
    {
        FileRecord record;
        record.name = "notes.TXT";
        record.path = "/generic/documents";
        record.type = 1;
        record.size = 1024;
        record.modTime = time(nullptr);
        for (const auto& query : {"ext:txt size:<1mb", "doc:", "type:file", "dm:today"}) {
            auto ast = QueryParser::parse(query);
            check(ast && SearchEngine::matchesMetadataFilter(*ast, record),
                  "ContentIndex: shared metadata evaluator accepts matching filters");
        }
        for (const auto& query : {"ext:swift", "size:>1mb", "type:folder", "dm:<2000-01-01"}) {
            auto ast = QueryParser::parse(query);
            check(ast && !SearchEngine::matchesMetadataFilter(*ast, record),
                  "ContentIndex: shared metadata evaluator rejects nonmatching filters");
        }
    }

    // Create text file
    {
        std::ofstream ofs(tmpDir + "/text.txt");
        ofs << "This is a plain text file with content for trigram indexing.";
    }

    // Create binary file (with NUL byte)
    {
        FILE* f = fopen((tmpDir + "/binary.bin").c_str(), "wb");
        const char data[] = "some\0binary";
        fwrite(data, 1, sizeof(data) - 1, f);
        fclose(f);
    }

    // isBinaryFile was removed — binary detection is handled internally during indexing
    ContentIndex ci;
    ci.setExtensions({"txt", "", "bin"});
    auto configuredExtensions = ci.getExtensions();
    check(std::find(configuredExtensions.begin(), configuredExtensions.end(), "") ==
              configuredExtensions.end(),
          "ContentIndex: empty extensions are discarded before persistence");

    auto indexed = ci.indexFile(0, tmpDir + "/text.txt");
    check(indexed == ContentIndexUpdate::Upserted, "ContentIndex: indexFile succeeds for text file");

    auto binaryIndexed = ci.indexFile(1, tmpDir + "/binary.bin");
    check(binaryIndexed == ContentIndexUpdate::Unchanged, "ContentIndex: indexFile rejects binary file");
    check(ci.indexedFileCount() == 1, "ContentIndex: 1 file indexed");

    auto resolver = [&](uint32_t idx, std::string& path) {
        if (idx != 0) return false;
        path = tmpDir + "/text.txt";
        return true;
    };
    auto matches = ci.query("trigram", 100, resolver);
    check(!matches.empty(), "ContentIndex: query 'trigram' returns matches");
    check(matches[0].fileIndex == 0, "ContentIndex: match has correct fileIndex");

    auto noMatch = ci.query("zzzznotfound", 100, resolver);
    check(noMatch.empty(), "ContentIndex: query for non-existent keyword returns empty");

    // Invalid UTF-8 elsewhere in a text-like file must not hide an ASCII match.
    {
        const std::string invalidPath = tmpDir + "/invalid-utf8.txt";
        FILE* f = fopen(invalidPath.c_str(), "wb");
        const unsigned char bytes[] = {
            'p', 'r', 'e', 'f', 'i', 'x', ' ', 0xff, ' ',
            'H', 'e', 'L', 'L', 'o', ' ', 's', 'u', 'f', 'f', 'i', 'x'
        };
        fwrite(bytes, 1, sizeof(bytes), f);
        fclose(f);

        ContentIndex invalidIndex;
        invalidIndex.setExtensions({"txt"});
        check(invalidIndex.indexFile(9, invalidPath) == ContentIndexUpdate::Upserted,
              "ContentIndex: text-like invalid UTF-8 fixture indexed");
        auto invalidMatches = invalidIndex.query("hello", 10,
            [&](uint32_t idx, std::string& path) {
                if (idx != 9) return false;
                path = invalidPath;
                return true;
            });
        check(invalidMatches.size() == 1,
              "ContentIndex: ASCII match survives surrounding invalid UTF-8");
    }

    // Test persistence
    std::string savePath = tmpDir + "/ci.bin";
    bool saved = ci.saveToFile(savePath);
    check(saved, "ContentIndex: saveToFile succeeds");

    ContentIndex ci2;
    bool loaded = ci2.loadFromFile(savePath);
    check(loaded, "ContentIndex: loadFromFile succeeds");
    check(ci2.indexedFileCount() == 1, "ContentIndex: loaded index has 1 file");

    auto matches2 = ci2.query("trigram", 100, resolver);
    check(!matches2.empty(), "ContentIndex: loaded index can query successfully");
    check(ci2.getExtensions() == std::vector<std::string>{"txt", "bin"} ||
          ci2.getExtensions() == std::vector<std::string>{"bin", "txt"},
          "ContentIndex: persisted extension configuration is restored");

    // Unicode lowercasing and canonical equivalence must agree between index and query.
    {
        const std::string unicodePath = tmpDir + "/unicode.txt";
        { std::ofstream out(unicodePath); out << "CAF\xC3\x89 re\xCC\x81sume\xCC\x81"; }
        ContentIndex unicodeIndex;
        unicodeIndex.setExtensions({"txt"});
        check(unicodeIndex.indexFile(7, unicodePath) == ContentIndexUpdate::Upserted,
              "ContentIndex: Unicode fixture indexed");
        auto unicodeMatches = unicodeIndex.query("caf\xC3\xA9 R\xC3\x89SUM\xC3\x89", 10,
            [&](uint32_t idx, std::string& path) {
                if (idx != 7) return false;
                path = unicodePath;
                return true;
            });
        check(unicodeMatches.size() == 1,
              "ContentIndex: Unicode case and NFC/NFD variants match end to end");
    }

    // Test: indexFile returns false for unchanged file (no spurious WAL writes)
    ContentIndex ci3;
    ci3.setExtensions({"txt"});
    auto first = ci3.indexFile(0, tmpDir + "/text.txt");
    check(first == ContentIndexUpdate::Upserted, "ContentIndex: first indexFile returns updated");
    auto second = ci3.indexFile(0, tmpDir + "/text.txt");
    check(second == ContentIndexUpdate::Unchanged, "ContentIndex: second indexFile (unchanged) returns unchanged");
    check(ci3.indexedFileCount() == 1, "ContentIndex: still 1 file indexed after duplicate call");

    // A sparse but structurally valid file must be rejected by the preflight
    // memory budget before any large trigram vectors are allocated.
    {
        const std::string oversizedPath = tmpDir + "/oversized-ci.bin";
        FILE* f = fopen(oversizedPath.c_str(), "wb");
        const char magic[4] = {'M', 'E', 'C', 'I'};
        const uint32_t version = 5;
        const uint64_t maxFileSize = 1024 * 1024;
        const uint32_t extensionCount = 0;
        const uint32_t fileCount = 1'000;
        fwrite(magic, 1, sizeof(magic), f);
        fwrite(&version, sizeof(version), 1, f);
        fwrite(&maxFileSize, sizeof(maxFileSize), 1, f);
        fwrite(&extensionCount, sizeof(extensionCount), 1, f);
        fwrite(&fileCount, sizeof(fileCount), 1, f);
        for (uint32_t i = 0; i < fileCount; ++i) {
            const uint32_t pathLen = 0;
            const uint64_t hash = 0;
            const uint32_t triCount = 1'000'000;
            const int64_t timestamps[3]{};
            fwrite(&i, sizeof(i), 1, f);
            fwrite(&pathLen, sizeof(pathLen), 1, f);
            fwrite(&hash, sizeof(hash), 1, f);
            fwrite(&triCount, sizeof(triCount), 1, f);
            fseek(f, static_cast<long>(triCount * sizeof(Trigram)), SEEK_CUR);
            fwrite(timestamps, sizeof(int64_t), 3, f);
        }
        fclose(f);

        ContentIndex oversizedIndex;
        check(!oversizedIndex.loadFromFile(oversizedPath),
              "ContentIndex: load rejects files exceeding the memory budget");
    }

    fs::remove_all(tmpDir);
    std::cout << "\n";
}
