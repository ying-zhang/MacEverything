#import "MacSearchBridge_Internal.h"
#import "MacSearchBridge+Content.h"
#include "Logger.h"
#include <unordered_map>
#include <unordered_set>
#include "QueryParser.h"

@implementation MacSearchBridge (Content)

- (nullable NSArray<MEContentResult *> *)queryContent:(NSString *)keyword
                                  maxResults:(uint32_t)maxResults
                                  sessionId:(uint64_t)sessionId
                                  fileFilter:(NSString *)fileFilter
                                  pathFilter:(NSString *)pathFilter
                            includeFilenames:(BOOL)includeFilenames {
    auto queryStart = std::chrono::steady_clock::now();
    auto engine = _serviceEngine->safeEngine();
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!engine || !contentIndex) return nil;

    std::string key([keyword UTF8String]);
    if (key.empty()) return @[];

    auto filter = QueryParser::parse(std::string([fileFilter UTF8String]));
    const std::string pathNeedle = me::normalizeNFC(me::toLower(std::string([pathFilter UTF8String])));
    auto service = _serviceEngine;
    NSMutableArray<MEContentResult *> *results = nil;
    auto session = engine->acquireSessionGeneration(sessionId);
    auto cancel = [generation = session.first, expected = session.second] {
        return generation->load(std::memory_order_acquire) != expected;
    };
    const auto filenameMatcher = includeFilenames
        ? SearchEngine::makeLiteralFilenameMatcher(key) : SearchEngine::FilenameMatcher{};
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (cancel()) return nil;
        const auto contentGeneration = contentIndex->waitForStableMapping(cancel);
        if (!contentGeneration) return nil;
        uint64_t generation = engine->compactionGeneration();
        auto matchesFilename = [&](uint32_t index) {
            return filenameMatcher && engine->matchesFilename(index, generation, filenameMatcher);
        };
        auto matches = contentIndex->query(key, maxResults,
            [service, engine, generation, &filter, &pathNeedle](uint32_t index, std::string& fullPath) {
                if (fullPath.empty() || !service->isContentPathAllowed(fullPath)) return false;
                if (!pathNeedle.empty() &&
                    me::normalizeNFC(me::toLower(fullPath)).find(pathNeedle) == std::string::npos) return false;
                if (!filter) return true;
                bool accepted = false;
                engine->forEachRecordWithPathIfGeneration({index}, generation,
                    [&](uint32_t, const FileRecord& record, const std::string&) {
                        accepted = SearchEngine::matchesMetadataFilter(*filter, record);
                    });
                return accepted;
            }, cancel, includeFilenames ? std::function<bool(uint32_t)>(matchesFilename) : nullptr);
        if (contentIndex->mappingGeneration() != *contentGeneration) continue;
        if (matches.empty() && !includeFilenames) {
            if (engine->compactionGeneration() == generation) return @[];
            continue;
        }

        std::vector<uint32_t> indices;
        indices.reserve(matches.size());
        std::unordered_map<uint32_t, const ContentMatch *> matchByIndex;
        matchByIndex.reserve(matches.size());
        std::unordered_set<uint32_t> jointIndices;
        for (const auto& match : matches) {
            if (matchesFilename(match.fileIndex)) jointIndices.insert(match.fileIndex);
            indices.push_back(match.fileIndex);
            matchByIndex[match.fileIndex] = &match;
        }

        results = [NSMutableArray arrayWithCapacity:matches.size()];
        bool stable = engine->forEachRecordWithPathIfGeneration(
            indices, generation, [&](uint32_t idx, const FileRecord& record, const std::string& path) {
                if (record.type != 1) return;
                auto matchIt = matchByIndex.find(idx);
                if (matchIt == matchByIndex.end()) return;
                const auto& match = *matchIt->second;
                std::string fullPath = SearchEngine::makeFullPath(path, record.name);
                NSString *nsFileName = MEStringFromUTF8(record.name);
                NSString *nsFilePath = MEStringFromUTF8(fullPath);
                NSString *nsSnippet = MEStringFromUTF8(match.snippet);
                MEContentResult *result = [[MEContentResult alloc]
                    initWithFileName:nsFileName
                            filePath:nsFilePath
                             snippet:nsSnippet
                         matchOffset:match.matchOffset
                            fileType:record.type
                                size:record.size
                             modTime:record.modTime];
                result.matchPriority = jointIndices.count(idx) > 0 ? 0 : 1;
                [results addObject:result];
            });
        if (cancel()) return nil;
        if (!stable || contentIndex->mappingGeneration() != *contentGeneration) {
            results = nil;
            continue;
        }
        if (includeFilenames && (maxResults == 0 || results.count < maxResults)) {
            // At most results.count filename hits can duplicate the existing
            // content rows. A query capped at maxResults still fills the list.
            const auto filenameIndices = engine->queryLiteralFilename(key, [fileFilter UTF8String],
                [pathFilter UTF8String], maxResults, session.second, session.first.get());
            if (cancel()) return nil;
            std::unordered_set<std::string> paths;
            for (MEContentResult *result in results) paths.insert([result.filePath UTF8String]);
            stable = engine->forEachRecordWithPathIfGeneration(filenameIndices, generation,
                [&](uint32_t, const FileRecord& record, const std::string& path) {
                    if (maxResults > 0 && results.count >= maxResults) return;
                    const auto fullPath = SearchEngine::makeFullPath(path, record.name);
                    if (!paths.insert(fullPath).second) return;
                    MEContentResult *result = [[MEContentResult alloc]
                        initWithFileName:MEStringFromUTF8(record.name)
                        filePath:MEStringFromUTF8(fullPath) snippet:@"" matchOffset:0
                        fileType:record.type size:record.size modTime:record.modTime];
                    result.matchPriority = 2;
                    [results addObject:result];
                });
        }
        if (cancel()) return nil;
        if (stable && contentIndex->mappingGeneration() == *contentGeneration) break;
        results = nil;
    }
    if (!results) {
        LOG_WARN("Bridge", "queryContent: compaction changed indices during retries");
        return nil;
    }

    auto queryElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - queryStart).count();
    if (queryElapsed > 0.1) {
        LOG_INFO("Bridge", "queryContent(\"" << key << "\") returned " << (uint32_t)results.count << " results in " << queryElapsed << "s");
    }

    return results;
}

- (void)setContentExtensions:(NSArray<NSString *> *)extensions {
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!contentIndex) return;
    std::vector<std::string> exts;
    exts.reserve(extensions.count);
    for (NSString *ext in extensions) {
        exts.push_back(std::string([ext UTF8String]));
    }
    contentIndex->setExtensions(exts);
    if (auto persistence = _serviceEngine->safeContentPersistence()) persistence->saveConfiguration();
}

- (void)setContentMaxFileSize:(uint64_t)bytes {
    _serviceEngine->setContentMaxFileSize(bytes);
}

- (uint32_t)contentIndexedFileCount {
    auto contentIndex = _serviceEngine->safeContentIndex();
    return contentIndex ? contentIndex->indexedFileCount() : 0;
}

- (NSArray<NSString *> *)contentDefaultExtensions {
    NSMutableArray<NSString *> *result = [NSMutableArray array];
    for (const auto& ext : ContentIndex::defaultExtensions()) {
        [result addObject:MEStringFromUTF8(ext)];
    }
    return result;
}

- (NSArray<NSString *> *)contentGetExtensions {
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!contentIndex) return @[];
    auto exts = contentIndex->getExtensions();
    NSMutableArray<NSString *> *result = [NSMutableArray arrayWithCapacity:exts.size()];
    for (const auto& ext : exts) {
        [result addObject:MEStringFromUTF8(ext)];
    }
    return result;
}

- (uint64_t)contentGetMaxFileSize {
    auto contentIndex = _serviceEngine->safeContentIndex();
    return contentIndex ? contentIndex->getMaxFileSize() : (1 * 1024 * 1024);
}

- (void)rebuildContentIndex {
    _serviceEngine->rebuildContentIndex();
}

- (void)clearContentIndex {
    _serviceEngine->clearContentIndex();
}

@end
