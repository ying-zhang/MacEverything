import Foundation
import Combine
import AppKit
import os

// MacSearchBridge owns a thread-safe C++ ServiceEngine and is explicitly used
// from background search/indexing tasks throughout the app.
extension MacSearchBridge: @unchecked Sendable {}
extension MEFileResult: @unchecked Sendable {}

private final class SearchSessionLifetime: @unchecked Sendable {
    final class QueryLease: @unchecked Sendable {
        private let finishHandler: @Sendable () -> Void
        private let lock = NSLock()
        private var finished = false

        init(_ finishHandler: @escaping @Sendable () -> Void) {
            self.finishHandler = finishHandler
        }

        func finish() {
            let shouldFinish = lock.withLock {
                guard !finished else { return false }
                finished = true
                return true
            }
            if shouldFinish { finishHandler() }
        }

        deinit { finish() }
    }

    private let bridge: MacSearchBridge
    private let sessionId: UInt64
    private let lock = NSLock()
    private var ownerReleased = false
    private var activeQueries = 0

    init(bridge: MacSearchBridge, sessionId: UInt64) {
        self.bridge = bridge
        self.sessionId = sessionId
    }

    func beginQuery() -> QueryLease {
        lock.withLock { activeQueries += 1 }
        return QueryLease { self.finishQuery() }
    }

    func releaseOwner() {
        let shouldRelease = lock.withLock {
            ownerReleased = true
            return activeQueries == 0
        }
        if shouldRelease { bridge.releaseSession(sessionId) }
    }

    private func finishQuery() {
        let shouldRelease = lock.withLock {
            activeQueries -= 1
            return ownerReleased && activeQueries == 0
        }
        if shouldRelease { bridge.releaseSession(sessionId) }
    }
}

struct FileItem: Identifiable, Sendable {
    static let fileTypeRegular: UInt8 = 1
    static let fileTypeDirectory: UInt8 = 2
    static let fileTypeApplication: UInt8 = 5

    let id: String      // path-based stable ID
    let name: String
    let path: String
    let type: UInt8
    let size: UInt64
    let modTime: time_t

    var fullPath: String {
        (path as NSString).appendingPathComponent(name)
    }

    var isRegularFile: Bool { type == Self.fileTypeRegular }
    var isFolder: Bool { type == Self.fileTypeDirectory }
    var isApplication: Bool {
        // Preserve app handling for symlinked or legacy records not classified as type 5.
        type == Self.fileTypeApplication || name.lowercased().hasSuffix(".app")
    }

    var fileExtension: String {
        if isFolder { return "" }
        let ext = name.hasPrefix(".") && !name.dropFirst().contains(".")
            ? String(name.dropFirst()).lowercased()
            : (name as NSString).pathExtension.lowercased()
        if ext.isEmpty, isApplication { return "app" }
        return ext
    }
}

enum QuickFilter: String, CaseIterable, Identifiable {
    case all
    case files
    case folders
    case documents
    case images
    case code
    case archives

    var id: String { rawValue }

    var title: String {
        switch self {
        case .all: return L10n.tr("All")
        case .files: return L10n.tr("Files")
        case .folders: return L10n.tr("Folders")
        case .documents: return L10n.tr("Docs")
        case .images: return L10n.tr("Images")
        case .code: return L10n.tr("Code")
        case .archives: return L10n.tr("Archives")
        }
    }

    var queryToken: String? {
        switch self {
        case .all: return nil
        case .files: return "type:file"
        case .folders: return "type:folder"
        case .documents: return "doc:"
        case .images: return "pic:"
        case .code: return "ext:swift;h;m;mm;cpp;c;hpp;rs;go;py;js;ts;tsx;jsx;java;kt;rb;php;sh;zsh;json;xml;yml;yaml;toml;sql;css;scss;html"
        case .archives: return "zip:"
        }
    }
}

struct ContentFileItem: Identifiable, Sendable {
    let matchPriority: Int
    let id: String      // stable identity is the full path
    let fileName: String
    let filePath: String
    let snippet: String
    let matchOffset: UInt32
    let fileType: UInt8
    let size: UInt64
    let modTime: time_t

    var fileItem: FileItem {
        FileItem(id: filePath, name: fileName,
                 path: (filePath as NSString).deletingLastPathComponent,
                 type: fileType, size: size, modTime: modTime)
    }
}

nonisolated private func fileItem(from result: MEFileResult) -> FileItem {
    FileItem(
        id: (result.path as NSString).appendingPathComponent(result.name),
        name: result.name, path: result.path,
        type: result.type, size: result.size, modTime: result.modTime
    )
}

@MainActor
final class SearchServiceModel: ObservableObject {
    static let shared = SearchServiceModel()

    @Published var isScanning: Bool = false
    @Published var scanComplete: Bool = false
    @Published var totalRecords: UInt32 = 0
    @Published var indexMemoryBytes: UInt64 = 0
    @Published var isMonitoring: Bool = false
    @Published var scannedCount: UInt64 = 0
    @Published var isContentIndexing: Bool = false
    @Published var contentIndexProgress: (indexed: UInt32, total: UInt32)?
    @Published var contentIndexedCount: UInt32 = 0
    @Published var contentIndexStorageBytes: UInt64 = 0
    @Published var isSyncing: Bool = false
    @Published var startupFailed: Bool = false
    @Published var startupFailureReason: String = ""

    private let bridge = MacSearchBridge.shared()
    private let settings = AppSettings.shared
    private var indexChangeTask: Task<Void, Never>?
    private var notificationObservers: [NSObjectProtocol] = []
    let refreshThrottle = IndexRefreshThrottle()

    private static let indexChangeThrottleNs: UInt64 = 5_000_000_000 // 5 seconds

    private static func localizedStartupFailureReason(_ reason: String) -> String {
        if reason.contains("another instance holds the index lock") {
            return L10n.tr("Another MacEverything instance is using this index.")
        }
        if reason.contains("cache path changed while the index lock is held") {
            return L10n.tr("The index location changed while MacEverything was running. Restart the app.")
        }
        if reason.contains("Full scan incomplete") || reason.contains("scan root unavailable") {
            return L10n.tr("A configured folder is unavailable. Connect the volume or remove the folder from indexed locations, then retry.")
        }
        return L10n.tr("MacEverything could not access the index. Check folder permissions and available disk space.")
    }

    private init() {
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .rebuildIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.rebuildIndex()
            }
        })
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .rebuildContentIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.rebuildContentIndex()
            }
        })
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .clearContentIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.clearContentIndex()
            }
        })
        notificationObservers.append(
            NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.willUnmountNotification,
                object: nil, queue: .main
            ) { [weak self] notification in
                Task { @MainActor in self?.handleVolumeWillUnmount(notification) }
            }
        )
        notificationObservers.append(
            NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.didUnmountNotification,
                object: nil, queue: .main
            ) { [weak self] notification in
                Task { @MainActor in self?.handleVolumeUnmounted(notification) }
            }
        )
        notificationObservers.append(
            NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.didMountNotification,
                object: nil, queue: .main
            ) { [weak self] notification in
                Task { @MainActor in self?.handleVolumeMounted(notification) }
            }
        )
        startIncremental()
    }

    func startIncremental() {
        isScanning = true
        scannedCount = 0
        startupFailed = false
        startupFailureReason = ""

        bridge.onScanProgress = { [weak self] fileCount, dirCount in
            Task { @MainActor in
                self?.scannedCount = fileCount + dirCount
            }
        }

        bridge.onContentIndexProgress = { [weak self] indexed, total in
            Task { @MainActor in
                guard let self else { return }
                guard self.settings.snapshot.contentIndexingEnabled else { return }
                self.isContentIndexing = true
                self.contentIndexProgress = (indexed, total)
            }
        }

        bridge.onContentIndexComplete = { [weak self] totalIndexed in
            Task { @MainActor in
                guard let self else { return }
                self.isContentIndexing = false
                self.contentIndexProgress = nil
                self.contentIndexedCount = totalIndexed
                self.refreshContentIndexInfo()
                NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
            }
        }

        bridge.onIndexChanged = { [weak self] in
            Task { @MainActor in
                self?.onIndexChanged()
            }
        }

        bridge.onStartupFailed = { [weak self] reason in
            Task { @MainActor in
                guard let self else { return }
                self.startupFailed = true
                self.startupFailureReason = Self.localizedStartupFailureReason(reason)
                self.isScanning = false
                self.scanComplete = false
                AppLogger.error("SearchService", "Startup failed: \(reason)")
            }
        }

        isContentIndexing = false
        contentIndexProgress = nil
        applyRuntimeConfiguration()
        refreshContentIndexInfo()

        bridge.startIncremental(from: "/",
                                cachePath: SearchViewModel.cachePath,
                                walPath: SearchViewModel.walPath) { [weak self] count, _ in
            Task { @MainActor in
                guard let self else { return }
                // If startup was aborted (e.g. another instance holds the lock),
                // do NOT treat 0 records as success — stay in the failed state.
                if self.startupFailed {
                    return
                }
                self.totalRecords = count
                self.indexMemoryBytes = self.bridge.indexMemoryApproxBytes()
                self.isScanning = false
                self.scanComplete = true
                self.isMonitoring = self.bridge.isMonitoring
                self.isSyncing = self.bridge.isSyncing
                self.refreshContentIndexInfo()
                NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
            }
        }
    }

    func applyRuntimeConfiguration() {
        let snapshot = settings.snapshot
        if !snapshot.contentIndexingEnabled {
            isContentIndexing = false
            contentIndexProgress = nil
        }
        bridge.setContentMaxFileSize(UInt64(snapshot.contentMaxFileSizeMB * 1024 * 1024))
        bridge.updateConfiguration(
            withScanRoots: snapshot.indexRoots,
            excludedPaths: snapshot.excludedPaths,
            excludedPatterns: snapshot.excludedPatterns,
            contentRoots: snapshot.contentIndexRoots,
            contentRootsUseMainIndex: snapshot.contentSearchUsesIndexRoots,
            contentExcludedPaths: snapshot.contentExcludedPaths,
            includeHidden: snapshot.indexHiddenFiles,
            includeSystem: snapshot.indexSystemFiles,
            includeAppBundleContents: snapshot.indexAppBundleContents,
            realtimeMonitoring: snapshot.refreshMode == .realtime,
            contentIndexingEnabled: snapshot.contentIndexingEnabled,
            automaticMaintenanceEnabled: snapshot.automaticMaintenanceEnabled,
            enablePinyinInitials: snapshot.enablePinyinInitials,
            enablePathSearchAcceleration: snapshot.enablePathSearchAcceleration,
            httpAuthenticationEnabled: snapshot.httpAuthenticationEnabled,
            httpPort: snapshot.httpServerEnabled ? UInt16(snapshot.httpPort) : UInt16(0)
        )
    }

    func rebuildIndex() {
        guard !isScanning else { return }
        indexChangeTask?.cancel()
        startupFailed = false
        startupFailureReason = ""
        scanComplete = false
        totalRecords = 0
        indexMemoryBytes = 0
        isMonitoring = false
        isSyncing = false

        applyRuntimeConfiguration()
        isScanning = true
        bridge.rebuildIndex { [weak self] count in
            Task { @MainActor in
                guard let self else { return }
                if self.startupFailed {
                    self.isScanning = false
                    self.scanComplete = false
                    return
                }
                self.totalRecords = count
                self.indexMemoryBytes = self.bridge.indexMemoryApproxBytes()
                self.isScanning = false
                self.scanComplete = true
                self.isMonitoring = self.bridge.isMonitoring
                self.isSyncing = self.bridge.isSyncing
                self.refreshContentIndexInfo()
                NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
            }
        }
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }

    func rebuildContentIndex() {
        applyRuntimeConfiguration()
        isContentIndexing = settings.snapshot.contentIndexingEnabled
        contentIndexProgress = nil
        DispatchQueue.global(qos: .utility).async { [bridge] in
            bridge.rebuildContentIndex()
        }
    }

    func clearContentIndex() {
        isContentIndexing = false
        contentIndexProgress = nil
        contentIndexedCount = 0
        contentIndexStorageBytes = 0
        DispatchQueue.global(qos: .utility).async { [bridge] in
            bridge.clearContentIndex()
        }
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }

    func refreshContentIndexInfo() {
        let fileManager = FileManager.default
        var paths = [SearchViewModel.contentIndexPath]
        if let names = try? fileManager.contentsOfDirectory(atPath: SearchViewModel.cacheDir) {
            paths.append(contentsOf: names.compactMap { name in
                guard name == "content_index.wal" || name.hasPrefix("content_index.wal.seg.") else {
                    return nil
                }
                return (SearchViewModel.cacheDir as NSString).appendingPathComponent(name)
            })
        }
        var total: UInt64 = 0
        for path in paths {
            guard let attrs = try? fileManager.attributesOfItem(atPath: path),
                  let size = attrs[.size] as? NSNumber else { continue }
            total += size.uint64Value
        }
        contentIndexedCount = bridge.contentIndexedFileCount()
        contentIndexStorageBytes = total
    }

    private static func normalizeVolumePath(_ url: URL) -> String {
        var p = url.path
        if p.count > 1 && p.hasSuffix("/") { p = String(p.dropLast()) }
        return p
    }

    private static func volumeOverlapsRoots(_ path: String, _ roots: [String]) -> Bool {
        roots.contains { root in
            if root == "/" { return true }
            return path == root || path.hasPrefix(root + "/") || root.hasPrefix(path + "/")
        }
    }

    private var monitoredRoots: [String] {
        let snapshot = settings.snapshot
        return ContentRootPolicy.monitoredRoots(indexRoots: snapshot.indexRoots,
            contentRoots: snapshot.contentIndexRoots, contentEnabled: snapshot.contentIndexingEnabled)
    }

    private func handleVolumeWillUnmount(_ notification: Notification) {
        guard let url = notification.userInfo?[NSWorkspace.volumeURLUserInfoKey] as? URL else { return }
        let path = Self.normalizeVolumePath(url)
        let roots = monitoredRoots
        guard Self.volumeOverlapsRoots(path, roots) else { return }
        AppLogger.info("VolumeMonitor", "Volume will unmount, pre-removing index: \(path)")
        bridge.markVolumeUnmounting(path)
        bridge.removeSubtree(path) { [weak self] removedCount in
            Task { @MainActor in
                guard let self else { return }
                AppLogger.info("VolumeMonitor", "Pre-removed \(removedCount) records for unmounting volume: \(path)")
                self.performIndexRefresh()
            }
        }
    }

    private func handleVolumeUnmounted(_ notification: Notification) {
        guard let url = notification.userInfo?[NSWorkspace.volumeURLUserInfoKey] as? URL else { return }
        let path = Self.normalizeVolumePath(url)
        let roots = monitoredRoots
        guard Self.volumeOverlapsRoots(path, roots) else {
            AppLogger.info("VolumeMonitor", "Volume unmounted but not overlapping search roots: \(path)")
            return
        }
        AppLogger.info("VolumeMonitor", "Volume unmounted, cleaning up: \(path)")
        bridge.refreshVolumeMonitoring()
        bridge.removeSubtree(path) { [weak self] removedCount in
            Task { @MainActor in
                guard let self else { return }
                self.bridge.clearVolumeUnmounting(path)
                if removedCount > 0 {
                    AppLogger.info("VolumeMonitor", "Removed \(removedCount) remaining records for unmounted volume: \(path)")
                }
                self.performIndexRefresh()
            }
        }
    }

    private func handleVolumeMounted(_ notification: Notification) {
        guard let url = notification.userInfo?[NSWorkspace.volumeURLUserInfoKey] as? URL else { return }
        let path = Self.normalizeVolumePath(url)
        let roots = monitoredRoots
        let matching = roots.filter { root in
            if root == "/" { return true }
            return root == path || root.hasPrefix(path + "/") || path.hasPrefix(root + "/")
        }
        guard !matching.isEmpty else {
            AppLogger.info("VolumeMonitor", "Volume mounted but no overlapping roots: \(path), searchRoots=\(roots)")
            return
        }
        AppLogger.info("VolumeMonitor", "Volume mounted, scheduling rescan: \(path), matching=\(matching)")
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
            guard let self else { return }
            self.applyRuntimeConfiguration()
            self.bridge.refreshVolumeMonitoring()
            for root in matching {
                let rescanPath = root.hasPrefix(path + "/") ? root : path
                AppLogger.info("VolumeMonitor", "Rescanning: \(rescanPath)")
                self.bridge.rescanSubtree(rescanPath) { [weak self] in
                    Task { @MainActor in
                        AppLogger.info("VolumeMonitor", "Rescan complete for: \(rescanPath)")
                        self?.performIndexRefresh()
                    }
                }
            }
        }
    }

    func onWindowFocusChanged(_ focused: Bool) {
        if refreshThrottle.focusChanged(focused) {
            performIndexRefresh()
            scheduleCooldown()
        }
    }

    private func onIndexChanged() {
        if refreshThrottle.indexChanged() {
            performIndexRefresh()
            scheduleCooldown()
        }
    }

    private func scheduleCooldown() {
        indexChangeTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: Self.indexChangeThrottleNs)
            guard let self else { return }
            self.indexChangeTask = nil
            if self.refreshThrottle.cooldownExpired() {
                self.performIndexRefresh()
                self.scheduleCooldown()
            }
        }
    }

    private func performIndexRefresh() {
        totalRecords = bridge.liveRecordCount()
        indexMemoryBytes = bridge.indexMemoryApproxBytes()
        isMonitoring = bridge.isMonitoring
        isSyncing = bridge.isSyncing
        refreshContentIndexInfo()
        AppLogger.info("ServiceModel", "performIndexRefresh: liveRecords=\(totalRecords), posting .searchServiceDidRefresh")
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }
}

@MainActor
class SearchViewModel: ObservableObject {
    @Published var searchText: String = ""
    @Published var displayItems: [FileItem] = []
    /// Number of columns in the grid result view. Written by ContentView's geometry
    /// so keyboard navigation can move up/down by a whole row. Ignored in list mode.
    @Published var gridColumnCount: Int = 1
    @Published var totalMatches: Int = 0
    @Published var resultLimitReached: Bool = false
    @Published var queryTimeMs: Double = 0
    @Published var isLoadingMore: Bool = false
    @Published var showingRecent: Bool = false
    @Published private(set) var searchMode: SearchMode
    @Published var isContentSearch: Bool = false
    @Published var contentQueryState: ContentQueryState = .idle

    var searchInput: SearchInput { SearchInput(text: searchText, mode: searchMode) }
    var canExportSearchResults: Bool {
        SearchExportPolicy.canExport(totalMatches: totalMatches, isContentSearch: isContentSearch, state: contentQueryState)
    }

    private var modeSwitchNeedsSearch = false
    private var submittedContentKeyword: String?

    func setSearchMode(_ mode: SearchMode) {
        let input = searchInput
        searchMode = mode
        settings.lastSearchMode = mode
        modeSwitchNeedsSearch = true
        // ContentView observes text mutations so the mode change is handled once.
        if input.hasContentPrefix {
            searchText = input.keyword
        } else {
            onSearchTextChanged()
        }
    }

    static func mode(for window: NSWindow) -> SearchMode? {
        (activeByWindow.object(forKey: window) as? SearchViewModel)?.searchMode
    }
    var contentResults: [ContentFileItem] {
        displayItems.compactMap { contentByPath[$0.id] }
    }

    func contentSnippet(for item: FileItem) -> String? {
        guard isContentSearch, let snippet = contentByPath[item.id]?.snippet, !snippet.isEmpty else { return nil }
        return snippet
    }
    @Published var contentSearchUnavailable: Bool = false
    @Published var ghostSuggestion: String? = nil
    @Published var selectedItemID: String? = nil
    @Published var selectedItemIDs: Set<String> = []
    @Published var selectionAnchorID: String? = nil
    @Published var scrollTargetItemID: String? = nil
    @Published var renameRequestedItemID: String? = nil
    @Published var quickFilter: QuickFilter = .all
    @Published var pathFilter: String = ""
    @Published var advancedFilters = AdvancedFilterState()

    @Published var highlightHints: [HighlightHint] = []

    private let bridge = MacSearchBridge.shared()
    private let service: SearchServiceModel
    private let settings = AppSettings.shared
    private let historyStore = SearchHistoryStore()
    private let searchOptions = SearchOptions.shared
    private var searchTask: Task<Void, Never>?
    private var advancedFilterTask: Task<Void, Never>?
    private var recentTask: Task<Void, Never>?
    private var settledTask: Task<Void, Never>?
    private var windowRestoreRefreshTask: Task<Void, Never>?
    private var optionsSink: AnyCancellable?
    private var cachedResults: [MEFileResult] = []
    private var contentByPath: [String: ContentFileItem] = [:]
    private var sourceItems: [FileItem] = []
    private var cachedItems: [FileItem] = []
    private var loadedCount: Int = 0
    private var searchGeneration: UInt64 = 0
    private let sessionId: UInt64
    private let sessionLifetime: SearchSessionLifetime
    private var allowQuickFilterAutoResetForCurrentSearch = false

    private static let pageSize: Int = 100

    static var cacheDir: String {
        let base = NSSearchPathForDirectoriesInDomains(
            .cachesDirectory, .userDomainMask, true
        ).first ?? NSTemporaryDirectory()
        let appCache = (base as NSString).appendingPathComponent("com.maceverything.app")
        try? FileManager.default.createDirectory(
            atPath: appCache, withIntermediateDirectories: true
        )
        return appCache
    }

    static var cachePath: String {
        return (cacheDir as NSString).appendingPathComponent("index.bin")
    }

    static var walPath: String {
        return (cacheDir as NSString).appendingPathComponent("index.wal")
    }

    static var pagesPath: String {
        return (cacheDir as NSString).appendingPathComponent("index.pages")
    }

    static var ptablePath: String {
        return (cacheDir as NSString).appendingPathComponent("index.ptable")
    }

    static var v6Path: String {
        return (cacheDir as NSString).appendingPathComponent("index.v6")
    }

    static var contentIndexPath: String {
        return (cacheDir as NSString).appendingPathComponent("content_index.bin")
    }

    static var contentWalPath: String {
        return (cacheDir as NSString).appendingPathComponent("content_index.wal")
    }

    init(initialMode: SearchMode? = nil) {
        let mode = initialMode ?? AppSettings.shared.initialSearchMode
        self.searchMode = mode
        self.isContentSearch = mode == .content
        self.contentSearchUnavailable = mode == .content && !AppSettings.shared.contentIndexingEnabled
        self.service = SearchServiceModel.shared
        let sessionId = Self.nextSessionId()
        self.sessionId = sessionId
        self.sessionLifetime = SearchSessionLifetime(bridge: MacSearchBridge.shared(),
                                                     sessionId: sessionId)
        optionsSink = searchOptions.objectWillChange.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.onSearchOptionsChanged()
            }
        }
    }

    deinit {
        sessionLifetime.releaseOwner()
    }

    // MARK: - Active-window bridge for menu commands

    /// Maps each search window to its view model so menu-bar commands can reach
    /// the currently active window's selection. Both sides are weak because the
    /// window's hosting controller owns the view model.
    private static let activeByWindow: NSMapTable<NSWindow, AnyObject> =
        NSMapTable<NSWindow, AnyObject>.weakToWeakObjects()

    /// Called by ContentView once it knows its hosting window.
    func registerActiveWindow(_ window: NSWindow) {
        Self.activeByWindow.setObject(self, forKey: window)
    }

    func unregisterActiveWindow(_ window: NSWindow) {
        if (Self.activeByWindow.object(forKey: window) as? SearchViewModel) === self {
            Self.activeByWindow.removeObject(forKey: window)
        }
    }

    /// Invoked by the menu-bar command: locates the view model for the
    /// frontmost search window and copies its selected paths.
    @MainActor
    static func copySelectedPathsInActiveWindow() {
        var candidates: [NSWindow] = []
        if let keyWindow = NSApp.keyWindow { candidates.append(keyWindow) }
        if let mainWindow = NSApp.mainWindow, !candidates.contains(where: { $0 === mainWindow }) {
            candidates.append(mainWindow)
        }
        let remainingWindows = NSApp.orderedWindows.filter { candidate in
            !candidates.contains(where: { $0 === candidate })
        }
        candidates.append(contentsOf: remainingWindows)

        for window in candidates {
            if let viewModel = activeByWindow.object(forKey: window) as? SearchViewModel {
                viewModel.copySelectedFile()
                return
            }
        }
    }

    private var maxResults: UInt32 {
        UInt32(settings.snapshot.maxResults)
    }

    private func onSearchOptionsChanged() {
        guard service.scanComplete, !searchText.isEmpty else { return }
        if isContentSearch { return } // These options apply to filename queries.
        searchTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        updateHighlightHints()
        performSearch(searchText)
    }

    private func updateHighlightHints() {
        if searchInput.mode == .content {
            let keyword = searchInput.keyword
            highlightHints = keyword.isEmpty ? [] : [HighlightHint(text: keyword)]
            return
        }
        let query = composedQuery(for: searchText)
        guard !query.isEmpty else { highlightHints = []; return }
        highlightHints = bridge.parseHighlightHints(query).map { HighlightHint(from: $0) }
    }

    private nonisolated static let sessionCounter = OSAllocatedUnfairLock(initialState: UInt64(0))

    private nonisolated static func nextSessionId() -> UInt64 {
        sessionCounter.withLock { value in
            value &+= 1
            return value
        }
    }

    func onSearchTextChanged() {
        let forceSearch = modeSwitchNeedsSearch
        modeSwitchNeedsSearch = false
        advancedFilterTask?.cancel()
        searchTask?.cancel()
        recentTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        isLoadingMore = false
        clearSelection()
        updateHighlightHints()
        let text = searchText
        let wasContentSearch = isContentSearch
        let input = searchInput
        isContentSearch = input.mode == .content
        if isContentSearch { ghostSuggestion = nil }
        contentKeyword = isContentSearch ? input.keyword : ""
        submittedContentKeyword = nil
        contentQueryState = .idle
        if wasContentSearch != isContentSearch {
            sourceItems = []; cachedItems = []; displayItems = []; contentByPath = [:]
            totalMatches = 0; loadedCount = 0; resultLimitReached = false
        }
        if isContentSearch && !contentKeyword.isEmpty {
            contentQueryState = ContentSearchPolicy.supports(contentKeyword, allowShort: settings.snapshot.allowShortContentQueries) ? .awaitingSubmit : .tooShort
        }
        if isContentSearch && (contentKeyword.isEmpty || contentQueryState == .tooShort) {
            sourceItems = []; cachedItems = []; displayItems = []; contentByPath = [:]
            totalMatches = 0; loadedCount = 0; resultLimitReached = false
        }
        contentSearchUnavailable = isContentSearch && !settings.snapshot.contentIndexingEnabled
        allowQuickFilterAutoResetForCurrentSearch = true

        if text.isEmpty {
            totalMatches = 0
            resultLimitReached = false
            queryTimeMs = 0
            cachedResults = []
            sourceItems = []
            cachedItems = []
            loadedCount = 0
            displayItems = []
            showingRecent = false
            contentByPath = [:]
            contentKeyword = "" // H-9: reset cached keyword
            ghostSuggestion = nil
            settledTask?.cancel()
            // Cancel any in-flight queries for this GUI session
            bridge.cancelSession(sessionId)
            if service.scanComplete && !isContentSearch {
                if advancedFilters.activeFilterCount > 0 {
                    searchTask = Task { @MainActor [weak self] in
                        try? await Task.sleep(nanoseconds: 20_000_000)
                        guard !Task.isCancelled, let self else { return }
                        self.performSearch("")
                    }
                } else if settings.snapshot.startupDisplayMode == .recent {
                    // Slight delay so the stale query's dispatch_apply threads
                    // detect the generation change and exit before we compete for the thread pool
                    recentTask = Task { @MainActor [weak self] in
                        try? await Task.sleep(nanoseconds: 20_000_000) // 20ms
                        guard !Task.isCancelled, let self else { return }
                        self.loadRecentFiles()
                    }
                }
            }
            return
        }
        showingRecent = false

        if isContentSearch && ContentSearchPolicy.isShort(input.keyword) { return }
        guard settings.snapshot.searchAsYouType || (forceSearch && !isContentSearch) else {
            updateGhostSuggestion()
            return
        }

        let isContentPrefix = input.mode == .content
        if isContentPrefix, settings.snapshot.contentIndexingEnabled {
            contentSearchUnavailable = false
            isContentSearch = true
            cachedResults = []
            clearSelection()

            let keyword = input.keyword
            contentKeyword = keyword // H-9: cache computed keyword
            guard !keyword.isEmpty else {
                contentByPath = [:]
                totalMatches = 0
                resultLimitReached = false
                queryTimeMs = 0
                return
            }

            guard ContentSearchPolicy.supports(keyword, allowShort: settings.snapshot.allowShortContentQueries) else {
                contentQueryState = .tooShort
                sourceItems = []; cachedItems = []; displayItems = []; contentByPath = [:]
                totalMatches = 0; loadedCount = 0; resultLimitReached = false
                return
            }
            contentQueryState = .searching
            searchTask = Task { @MainActor in
                // 300ms debounce for content search (heavier)
                try? await Task.sleep(nanoseconds: 300_000_000)
                guard !Task.isCancelled else { return }
                performContentSearch(keyword)
            }
        } else if isContentPrefix {
            isContentSearch = true
            contentSearchUnavailable = true
            contentByPath = [:]
            contentKeyword = currentContentSearchKeyword()
            totalMatches = 0
            resultLimitReached = false
            queryTimeMs = 0
            clearSelection()
        } else {
            isContentSearch = false
            contentSearchUnavailable = false
            contentByPath = [:]
            contentKeyword = "" // H-9: reset cached keyword

            searchTask = Task { @MainActor in
                let scalars = text.unicodeScalars
                let isSingleEnglishLetter = scalars.count == 1 && scalars.allSatisfy {
                    (65...90).contains(Int($0.value)) || (97...122).contains(Int($0.value))
                }
                let debounceNs: UInt64 = isSingleEnglishLetter ? 300_000_000 : 80_000_000
                try? await Task.sleep(nanoseconds: debounceNs)
                guard !Task.isCancelled else { return }
                performSearch(text)
            }
        }

        updateGhostSuggestion()
        scheduleHistoryRecord()
    }

    private func performSearch(_ keyword: String) {
        let bridge = self.bridge
        let maxResults = self.maxResults
        let pageSize = Self.pageSize
        let gen = searchGeneration
        let sessionId = self.sessionId
        let query = composedQuery(for: keyword)
        let sortField = settings.snapshot.sortField
        let sortAscending = settings.snapshot.sortAscending
        let pathNeedle = pathFilter.trimmingCharacters(in: .whitespacesAndNewlines)
        let sessionLease = sessionLifetime.beginQuery()
        Task.detached { [weak self] in
            defer { sessionLease.finish() }
            let start = CFAbsoluteTimeGetCurrent()
            // P-4: Use batch method — single engine lock, no NSNumber boxing
            let results = bridge.queryResults(query, maxResults: maxResults + 1, sessionId: sessionId)
            let elapsed = (CFAbsoluteTimeGetCurrent() - start) * 1000
            var items: [FileItem] = []
            items.reserveCapacity(min(results.count, Int(maxResults)))
            for r in results.prefix(Int(maxResults)) {
                items.append(fileItem(from: r))
            }
            let finalItems = items
            let pathFiltered = pathNeedle.isEmpty ? finalItems : finalItems.filter {
                $0.fullPath.localizedCaseInsensitiveContains(pathNeedle)
            }
            let preparedItems = Self.sorted(pathFiltered, field: sortField, ascending: sortAscending)
            let limitedResults = Array(results.prefix(Int(maxResults)))
            let limitReached = results.count > Int(maxResults)

            await MainActor.run { [weak self] in
                guard let self else { return }
                let currentGen = self.searchGeneration
                guard currentGen == gen else {
                    AppLogger.info("Search", "Discarding results for '\(query)': gen \(gen) != current \(currentGen), \(results.count) results dropped")
                    return
                }
                if finalItems.isEmpty,
                   self.quickFilter != .all,
                   self.settings.snapshot.autoResetQuickFilterOnEmptyResults,
                   self.allowQuickFilterAutoResetForCurrentSearch {
                    self.allowQuickFilterAutoResetForCurrentSearch = false
                    self.quickFilter = .all
                    AppLogger.info("Search", "Auto-resetting quickFilter for '\(query)' (0 results with filter)")
                    return
                }
                self.allowQuickFilterAutoResetForCurrentSearch = false
                self.cachedResults = limitedResults
                self.sourceItems = finalItems
                self.cachedItems = preparedItems
                self.applyCachedResults(pageSize: pageSize)
                self.totalMatches = self.cachedItems.count
                self.resultLimitReached = limitReached
                self.queryTimeMs = elapsed
                AppLogger.info("Search", "Displaying \(self.totalMatches) results for '\(query)' (engine returned \(results.count), gen=\(gen))")
            }
        }
    }

    var effectiveMaxResults: Int {
        let snapshot = settings.snapshot
        return isContentSearch ? snapshot.contentSearchMaxResults : snapshot.maxResults
    }

    private func performContentSearch(_ keyword: String) {
        guard settings.snapshot.contentIndexingEnabled, !keyword.isEmpty else {
            contentSearchUnavailable = !settings.snapshot.contentIndexingEnabled
            contentQueryState = .idle
            sourceItems = []; cachedItems = []; displayItems = []; loadedCount = 0
            contentByPath = [:]
            totalMatches = 0
            resultLimitReached = false
            return
        }
        let bridge = self.bridge
        let gen = searchGeneration
        let sessionId = self.sessionId
        guard ContentSearchPolicy.supports(keyword, allowShort: settings.snapshot.allowShortContentQueries) else {
            contentQueryState = .tooShort
            sourceItems = []; cachedItems = []; displayItems = []; loadedCount = 0
            contentByPath = [:]; totalMatches = 0; resultLimitReached = false
            return
        }
        contentQueryState = .searching
        let maxResults = settings.snapshot.contentSearchMaxResults
        var filterTokens = advancedFilters.queryTokens
        if let token = quickFilter.queryToken { filterTokens.insert(token, at: 0) }
        let fileFilter = filterTokens.joined(separator: " ")
        let pathNeedle = pathFilter.trimmingCharacters(in: .whitespacesAndNewlines)
        let includeFilenames = settings.snapshot.contentSearchIncludesFilenames
        let sessionLease = sessionLifetime.beginQuery()
        Task.detached { [weak self] in
            defer { sessionLease.finish() }
            let start = CFAbsoluteTimeGetCurrent()
            guard let results = bridge.queryContent(keyword, maxResults: UInt32(maxResults + 1),
                sessionId: sessionId, fileFilter: fileFilter, pathFilter: pathNeedle,
                includeFilenames: includeFilenames) else {
                await MainActor.run { [weak self] in
                    guard let self, self.searchGeneration == gen else { return }
                    self.contentQueryState = .updatingIndex
                    self.sourceItems = []
                    self.contentByPath = [:]
                    self.applySortedResults(pageSize: Self.pageSize)
                    self.totalMatches = 0
                    self.resultLimitReached = false
                    self.queryTimeMs = 0
                }
                return
            }
            let elapsed = (CFAbsoluteTimeGetCurrent() - start) * 1000

            var items: [ContentFileItem] = []
            items.reserveCapacity(min(results.count, maxResults))
            for r in results.prefix(maxResults) {
                items.append(ContentFileItem(
                    matchPriority: r.matchPriority,
                    id: r.filePath,
                    fileName: r.fileName,
                    filePath: r.filePath,
                    snippet: r.snippet,
                    matchOffset: r.matchOffset,
                    fileType: r.fileType, size: r.size, modTime: r.modTime
                ))
            }
            let finalItems = items
            let limitReached = results.count > maxResults

            await MainActor.run { [weak self] in
                guard let self, self.searchGeneration == gen else { return }
                if finalItems.isEmpty,
                   self.quickFilter != .all,
                   self.settings.snapshot.autoResetQuickFilterOnEmptyResults,
                   self.allowQuickFilterAutoResetForCurrentSearch {
                    self.allowQuickFilterAutoResetForCurrentSearch = false
                    self.quickFilter = .all
                    return
                }
                self.allowQuickFilterAutoResetForCurrentSearch = false
                self.contentQueryState = .complete
                self.contentByPath = Dictionary(finalItems.map { ($0.filePath, $0) }, uniquingKeysWith: { first, _ in first })
                self.sourceItems = finalItems.map(\.fileItem)
                self.applySortedResults(pageSize: Self.pageSize)
                self.totalMatches = self.cachedItems.count
                self.resultLimitReached = limitReached
                self.queryTimeMs = elapsed
            }
        }
    }

    func loadMore() {
        guard !isLoadingMore else { return }
        guard loadedCount < cachedItems.count else { return }

        isLoadingMore = true
        let currentLoaded = loadedCount
        let pageSize = Self.pageSize
        let gen = searchGeneration

        Task { @MainActor [weak self] in
            guard let self, self.searchGeneration == gen else {
                self?.isLoadingMore = false
                return
            }
            guard currentLoaded == self.loadedCount,
                  currentLoaded == self.displayItems.count,
                  currentLoaded < self.cachedItems.count else {
                self.isLoadingMore = false
                return
            }
            let nextEnd = min(currentLoaded + pageSize, self.cachedItems.count)
            self.displayItems.append(contentsOf: self.cachedItems[currentLoaded..<nextEnd])
            self.loadedCount = nextEnd
            self.isLoadingMore = false
        }
    }

    func clearContentResults() {
        searchTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        contentByPath = [:]
        contentSearchUnavailable = false
        totalMatches = 0
        resultLimitReached = false
        queryTimeMs = 0
        if isContentSearch {
            sourceItems = []
            cachedItems = []
            displayItems = []
            loadedCount = 0
            clearSelection()
        }
    }

    private func loadRecentFiles() {
        recentTask?.cancel()
        let bridge = self.bridge
        let gen = searchGeneration
        recentTask = Task.detached { [weak self] in
            // P-4: Use batch method — single engine lock, no NSNumber boxing
            let results = bridge.recentResults(100)
            var items: [FileItem] = []
            items.reserveCapacity(results.count)
            for r in results {
                guard !Task.isCancelled else { return }
                items.append(fileItem(from: r))
            }
            let finalItems = items
            await MainActor.run { [weak self] in
                guard let self, self.searchGeneration == gen else { return }
                self.cachedResults = results
                let quickFilteredItems = self.filteredByQuickFilter(finalItems)
                self.sourceItems = quickFilteredItems
                self.applySortedResults(pageSize: Self.pageSize)
                self.totalMatches = self.cachedItems.count
                self.resultLimitReached = false
                self.showingRecent = true
                self.queryTimeMs = 0
            }
        }
    }

    func sortBy(_ field: SortField) {
        if settings.sortField == field {
            settings.sortAscending.toggle()
        } else {
            settings.sortField = field
            settings.sortAscending = field == .modified || field == .size ? false : true
        }
        applySortedResults(pageSize: max(loadedCount, Self.pageSize))
    }

    func select(_ item: FileItem) {
        selectedItemIDs = [item.id]
        selectedItemID = item.id
        selectionAnchorID = item.id
    }

    func select(_ item: FileItem, extending: Bool, toggling: Bool) {
        if extending, let anchorID = selectionAnchorID,
           let anchorIndex = displayItems.firstIndex(where: { $0.id == anchorID }),
           let targetIndex = displayItems.firstIndex(where: { $0.id == item.id }) {
            let range = min(anchorIndex, targetIndex)...max(anchorIndex, targetIndex)
            selectedItemIDs = Set(displayItems[range].map(\.id))
            selectedItemID = item.id
            return
        }

        if toggling {
            if selectedItemIDs.contains(item.id) {
                selectedItemIDs.remove(item.id)
                selectedItemID = selectedItemIDs.first
            } else {
                selectedItemIDs.insert(item.id)
                selectedItemID = item.id
                selectionAnchorID = selectionAnchorID ?? item.id
            }
            return
        }

        select(item)
    }

    func prepareContextMenu(for item: FileItem) {
        if !selectedItemIDs.contains(item.id) {
            select(item)
        } else {
            selectedItemID = item.id
        }
    }

    func selectedItemsInDisplayOrder() -> [FileItem] {
        let ids = selectedItemIDs
        guard !ids.isEmpty else { return [] }
        return displayItems.filter { ids.contains($0.id) }
    }

    func clearSelection() {
        selectedItemID = nil
        selectedItemIDs = []
        selectionAnchorID = nil
        scrollTargetItemID = nil
    }

    func selectNext() -> Bool {
        guard !displayItems.isEmpty else { return false }
        if let currentID = selectedItemID,
           let idx = displayItems.firstIndex(where: { $0.id == currentID }) {
            let nextIdx = min(idx + 1, displayItems.count - 1)
            selectForKeyboard(displayItems[nextIdx])
        } else {
            if let first = displayItems.first { selectForKeyboard(first) }
        }
        return true
    }

    func selectPrevious() -> Bool {
        guard !displayItems.isEmpty else { return false }
        if let currentID = selectedItemID,
           let idx = displayItems.firstIndex(where: { $0.id == currentID }) {
            if idx == 0 { return false }
            selectForKeyboard(displayItems[idx - 1])
        } else {
            if let last = displayItems.last { selectForKeyboard(last) }
        }
        return true
    }

    func selectGridDown() -> Bool {
        guard !displayItems.isEmpty else { return false }
        let currentIndex = selectedItemID.flatMap { currentID in
            displayItems.firstIndex(where: { $0.id == currentID })
        }
        guard let nextIndex = GridNavigation.downIndex(
            currentIndex: currentIndex,
            itemCount: displayItems.count,
            columns: gridColumnCount
        ) else { return false }
        selectForKeyboard(displayItems[nextIndex])
        return true
    }

    func selectGridUp() -> Bool {
        guard !displayItems.isEmpty else { return false }
        let currentIndex = selectedItemID.flatMap { currentID in
            displayItems.firstIndex(where: { $0.id == currentID })
        }
        guard let nextIndex = GridNavigation.upIndex(
            currentIndex: currentIndex,
            itemCount: displayItems.count,
            columns: gridColumnCount
        ) else { return false }
        selectForKeyboard(displayItems[nextIndex])
        return true
    }

    func selectGridRight() -> Bool {
        guard !displayItems.isEmpty else { return false }
        let currentIndex = selectedItemID.flatMap { currentID in
            displayItems.firstIndex(where: { $0.id == currentID })
        }
        guard let nextIndex = GridNavigation.rightIndex(
            currentIndex: currentIndex,
            itemCount: displayItems.count
        ) else { return false }
        selectForKeyboard(displayItems[nextIndex])
        return true
    }

    func selectGridLeft() -> Bool {
        guard !displayItems.isEmpty else { return false }
        let currentIndex = selectedItemID.flatMap { currentID in
            displayItems.firstIndex(where: { $0.id == currentID })
        }
        guard let nextIndex = GridNavigation.leftIndex(
            currentIndex: currentIndex,
            itemCount: displayItems.count
        ) else { return false }
        selectForKeyboard(displayItems[nextIndex])
        return true
    }

    func openSelectedOrFirst() {
        if let selectedItemID,
           let selected = displayItems.first(where: { $0.id == selectedItemID }) {
            openFile(selected)
        } else if let first = displayItems.first {
            openFile(first)
        }
    }

    func revealSelectedOrFirst() {
        if let selectedItemID,
           let selected = displayItems.first(where: { $0.id == selectedItemID }) {
            FileActions.revealInFinder(selected)
        } else if let first = displayItems.first {
            FileActions.revealInFinder(first)
        }
    }

    func activateSelectedOrFirstResult() -> Bool {
        guard let first = displayItems.first else { return false }
        if let selectedItemID,
           let selected = displayItems.first(where: { $0.id == selectedItemID }) {
            openFile(selected)
        } else {
            select(first)
        }
        return true
    }

    func requestRenameForSelected() {
        guard let id = selectedItemID else { return }
        renameRequestedItemID = id
    }

    func deleteSelectedFile() {
        let items = selectedItemsInDisplayOrder()
        guard !items.isEmpty else { return }
        var removed: [String] = []
        for item in items {
            let fullPath = item.fullPath
            do {
                try FileManager.default.trashItem(at: URL(fileURLWithPath: fullPath), resultingItemURL: nil)
                removed.append(item.id)
            } catch {
                NSSound.beep()
            }
        }
        for id in removed {
            removeItemFromResults(id: id)
        }
    }

    func deleteItem(_ item: FileItem) {
        let fullPath = item.fullPath
        do {
            try FileManager.default.trashItem(at: URL(fileURLWithPath: fullPath), resultingItemURL: nil)
            removeItemFromResults(id: item.id)
        } catch {
            NSSound.beep()
        }
    }

    func removeItemFromResults(id: String) {
        contentByPath.removeValue(forKey: id)
        displayItems.removeAll { $0.id == id }
        cachedItems.removeAll { $0.id == id }
        sourceItems.removeAll { $0.id == id }
        loadedCount = displayItems.count
        totalMatches = cachedItems.count
        if selectedItemID == id {
            selectedItemID = nil
        }
        selectedItemIDs.remove(id)
        if selectionAnchorID == id {
            selectionAnchorID = selectedItemID
        }
    }

    func updateItemName(oldID: String, newName: String) {
        var newID: String?
        let updateIn = { (items: inout [FileItem]) in
            if let idx = items.firstIndex(where: { $0.id == oldID }) {
                let old = items[idx]
                let computedID = (old.path as NSString).appendingPathComponent(newName)
                newID = computedID
                items[idx] = FileItem(id: computedID, name: newName,
                                      path: old.path, type: old.type,
                                      size: old.size, modTime: old.modTime)
            }
        }
        updateIn(&displayItems)
        updateIn(&cachedItems)
        updateIn(&sourceItems)
        if selectedItemID == oldID {
            selectedItemID = newID
        }
        if selectedItemIDs.remove(oldID) != nil, let newID {
            selectedItemIDs.insert(newID)
        }
        if selectionAnchorID == oldID {
            selectionAnchorID = newID
        }
        if let newID, let content = contentByPath.removeValue(forKey: oldID) {
            contentByPath[newID] = ContentFileItem(
                matchPriority: content.matchPriority,
                id: newID, fileName: newName, filePath: newID, snippet: content.snippet,
                matchOffset: content.matchOffset, fileType: content.fileType,
                size: content.size, modTime: content.modTime)
        }
        if let newID {
            bridge.refreshRenamedPath(from: oldID, to: newID)
        }
    }

    func copySelectedFile() {
        let items = selectedItemsInDisplayOrder()
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects(items.map { NSURL(fileURLWithPath: $0.fullPath) })
    }

    func selectedFileURLs() -> [URL] {
        selectedItemsInDisplayOrder().map { URL(fileURLWithPath: $0.fullPath) }
    }

    /// All results after quick/path/advanced filtering, including pages that
    /// have not yet been appended to displayItems.
    func fileItemsForExport() -> [FileItem] {
        SearchExportSnapshot.completeResults(cached: cachedItems, visible: displayItems)
    }

    func contentItemsForExport() -> [ContentFileItem] {
        fileItemsForExport().compactMap { contentByPath[$0.id] }
    }

    private func applySortedResults(pageSize: Int) {
        let ordered = sorted(filteredByPath(sourceItems))
        if isContentSearch {
            cachedItems = (0...2).flatMap { priority in
                ordered.filter { contentByPath[$0.id]?.matchPriority == priority }
            }
        } else {
            cachedItems = ordered
        }
        applyCachedResults(pageSize: pageSize)
    }

    private func applyCachedResults(pageSize: Int) {
        loadedCount = min(pageSize, cachedItems.count)
        displayItems = Array(cachedItems.prefix(loadedCount))
        selectedItemIDs = selectedItemIDs.intersection(Set(cachedItems.map(\.id)))
        if let selectedItemID, !selectedItemIDs.contains(selectedItemID) {
            self.selectedItemID = selectedItemIDs.first
        }
        if let selectionAnchorID, !selectedItemIDs.contains(selectionAnchorID) {
            self.selectionAnchorID = selectedItemID
        }
    }

    private func sorted(_ items: [FileItem]) -> [FileItem] {
        let snapshot = settings.snapshot
        return Self.sorted(items, field: snapshot.sortField, ascending: snapshot.sortAscending)
    }

    private nonisolated static func sorted(_ items: [FileItem], field: SortField,
                                           ascending: Bool) -> [FileItem] {
        guard field != .relevance else { return items }

        let groupByType = field != .path
        return items.sorted { lhs, rhs in
            if groupByType {
                let lhsIsDir = lhs.isFolder
                let rhsIsDir = rhs.isFolder
                if lhsIsDir != rhsIsDir { return lhsIsDir }
            }
            let result: ComparisonResult
            switch field {
            case .relevance:
                result = .orderedSame
            case .name:
                result = lhs.name.localizedCaseInsensitiveCompare(rhs.name)
            case .ext:
                result = lhs.fileExtension.localizedCaseInsensitiveCompare(rhs.fileExtension)
            case .path:
                result = lhs.fullPath.localizedCaseInsensitiveCompare(rhs.fullPath)
            case .size:
                result = lhs.size == rhs.size ? .orderedSame : (lhs.size < rhs.size ? .orderedAscending : .orderedDescending)
            case .modified:
                result = lhs.modTime == rhs.modTime ? .orderedSame : (lhs.modTime < rhs.modTime ? .orderedAscending : .orderedDescending)
            }
            if result == .orderedSame {
                let fallback = lhs.fullPath.localizedCaseInsensitiveCompare(rhs.fullPath)
                return fallback == .orderedAscending
            }
            return ascending ? result == .orderedAscending : result == .orderedDescending
        }
    }

    private func openFile(_ item: FileItem) {
        FileActions.open(item)
    }

    private func selectForKeyboard(_ item: FileItem) {
        select(item)
        scrollTargetItemID = item.id
    }

    func onWindowFocusChanged(_ focused: Bool) {
        if !focused {
            // Record search text to history when window loses focus
            let text = searchText
            let lower = text.lowercased()
            if searchInput.mode == .filename && text.count >= 2 && !lower.hasPrefix("infile:") && !lower.hasPrefix("content:") {
                historyStore.recordQuery(text)
            }
        }
        service.onWindowFocusChanged(focused)
    }

    func refreshForServiceUpdate() {
        guard service.scanComplete else {
            searchTask?.cancel()
            recentTask?.cancel()
            searchGeneration &+= 1
            bridge.cancelSession(sessionId)
            cachedResults = []
            sourceItems = []
            cachedItems = []
            displayItems = []
            contentByPath = [:]
            loadedCount = 0
            totalMatches = 0
            resultLimitReached = false
            showingRecent = false
            clearSelection()
            AppLogger.info("Search", "Cleared results while index rebuild is in progress")
            return
        }
        let liveCount = bridge.liveRecordCount()
        AppLogger.info("Search", "refreshForServiceUpdate: liveRecordCount=\(liveCount), searchText='\(searchText)'")
        if isContentSearch {
            refreshContentSearch()
        } else if !searchText.isEmpty || advancedFilters.activeFilterCount > 0 {
            searchTask?.cancel()
            recentTask?.cancel()
            searchGeneration &+= 1
            bridge.cancelSession(sessionId)
            updateHighlightHints()
            performSearch(searchText)
        } else if showingRecent && settings.snapshot.startupDisplayMode == .recent {
            loadRecentFiles()
        } else if !isContentSearch && searchText.isEmpty && displayItems.isEmpty && settings.snapshot.startupDisplayMode == .recent {
            loadRecentFiles()
        }
    }

    func refreshAfterWindowRestore() {
        guard service.scanComplete else { return }

        let textSnapshot = searchText
        let contentKeywordSnapshot = contentKeyword
        let isContentSnapshot = isContentSearch
        windowRestoreRefreshTask?.cancel()
        windowRestoreRefreshTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 100_000_000)
            guard !Task.isCancelled, let self else { return }
            guard self.searchText == textSnapshot,
                  self.contentKeyword == contentKeywordSnapshot,
                  self.isContentSearch == isContentSnapshot else { return }
            self.performWindowRestoreRefresh()
        }
    }

    private func performWindowRestoreRefresh() {
        if isContentSearch {
            refreshContentSearch()
            return
        }
        searchTask?.cancel()
        recentTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        updateHighlightHints()

        if !searchText.isEmpty || advancedFilters.activeFilterCount > 0 {
            showingRecent = false
            allowQuickFilterAutoResetForCurrentSearch = false
            performSearch(searchText)
        } else if showingRecent || settings.snapshot.startupDisplayMode == .recent {
            loadRecentFiles()
        }
    }

    private func refreshContentSearch() {
        guard let keyword = ContentSearchPolicy.refreshKeyword(
            searchInput.keyword, searchAsYouType: settings.snapshot.searchAsYouType,
            submittedKeyword: submittedContentKeyword, allowShort: settings.snapshot.allowShortContentQueries) else { return }
        searchTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        updateHighlightHints()
        performContentSearch(keyword)
    }

    private func currentContentSearchKeyword() -> String {
        searchInput.keyword
    }

    func onContentFilenameMatchingChanged() {
        guard service.scanComplete, isContentSearch, searchInput.mode == .content else { return }
        refreshContentSearch()
    }

    func onQuickFilterChanged() {
        guard service.scanComplete else { return }
        advancedFilterTask?.cancel()
        allowQuickFilterAutoResetForCurrentSearch = false
        rerunCurrentSearch()
    }

    func onPathFilterChanged() {
        guard service.scanComplete else { return }
        rerunCurrentSearch()
    }

    func onAdvancedFiltersChanged(from oldValue: AdvancedFilterState,
                                  to newValue: AdvancedFilterState) {
        advancedFilterTask?.cancel()
        guard service.scanComplete else { return }
        allowQuickFilterAutoResetForCurrentSearch = false

        guard oldValue.hasSamePresets(as: newValue) else {
            rerunCurrentSearch()
            return
        }

        advancedFilterTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 120_000_000)
            guard !Task.isCancelled,
                  let self,
                  self.service.scanComplete else { return }
            self.rerunCurrentSearch()
        }
    }

    func clearAdvancedFilters() {
        advancedFilters = AdvancedFilterState()
    }

    var hasMoreResults: Bool {
        loadedCount < cachedItems.count
    }

    // H-9: Cached to avoid recomputing lowercased() + hasPrefix on every access
    private(set) var contentKeyword: String = ""

    // MARK: - Ghost text autocomplete

    private static let systemKeywords: [String] = [
        // Basic filters (most common first)
        "ext:", "size:", "file:", "folder:", "path:", "nopath:", "parent:", "depth:", "len:",
        // Date filters
        "dm:", "dc:", "da:", "datemodified:", "datecreated:", "dateaccessed:",
        // Modifiers
        "case:", "nocase:", "regex:", "ww:", "wfn:", "wholeword:", "wholefilename:",
        // Macros
        "audio:", "video:", "pic:", "doc:", "exe:", "zip:",
        // Other
        "content:", "type:",
    ]

    private static func systemKeywordMatch(for text: String) -> String? {
        let lower = text.lowercased()
        // Only match single partial words: no spaces, no colon already present
        guard !lower.isEmpty, !lower.contains(" "), !lower.contains(":") else { return nil }

        let matches = systemKeywords.filter { $0.hasPrefix(lower) }
        // Prefer shorter keywords, then alphabetical
        return matches.min { a, b in
            if a.count != b.count { return a.count < b.count }
            return a < b
        }
    }

    private func updateGhostSuggestion() {
        let text = searchText
        let lowerGhost = text.lowercased()
        guard searchInput.mode == .filename, !text.isEmpty, !lowerGhost.hasPrefix("infile:"), !lowerGhost.hasPrefix("content:") else {
            ghostSuggestion = nil
            return
        }
        // Priority 1: search history match
        if let match = historyStore.bestMatch(for: text),
           match.lowercased() != text.lowercased() {
            ghostSuggestion = text + match.dropFirst(text.count)
            return
        }
        // Priority 2: system keyword match
        if let keyword = Self.systemKeywordMatch(for: text) {
            ghostSuggestion = text + keyword.dropFirst(text.count)
            return
        }
        ghostSuggestion = nil
    }

    private func scheduleHistoryRecord() {
        settledTask?.cancel()
        let text = searchText
        let lowerHist = text.lowercased()
        guard searchInput.mode == .filename, text.count >= 2, !lowerHist.hasPrefix("infile:"), !lowerHist.hasPrefix("content:") else { return }
        settledTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 2_000_000_000) // 2 seconds
            guard !Task.isCancelled, let self, self.searchText == text, self.searchInput.mode == .filename else { return }
            self.historyStore.recordQuery(text)
        }
    }

    func acceptGhostSuggestion() {
        guard searchInput.mode == .filename, let suggestion = ghostSuggestion else { return }
        searchText = suggestion
        ghostSuggestion = nil
        historyStore.recordQuery(suggestion)
        if !settings.snapshot.searchAsYouType {
            onSearchTextChanged()
            if !suggestion.isEmpty {
                performSearch(suggestion)
            }
        }
    }

    func submitSearch() {
        guard !searchText.isEmpty else { return }
        if settings.snapshot.searchAsYouType && (!isContentSearch || contentQueryState == .complete) {
            if settings.snapshot.enterKeyAction == .rename && selectedItemID != nil {
                requestRenameForSelected()
                return
            }
            if activateSelectedOrFirstResult() {
                return
            }
        }
        searchTask?.cancel()
        recentTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        allowQuickFilterAutoResetForCurrentSearch = true
        showingRecent = false
        let isSubmitContent = searchInput.mode == .content
        if isSubmitContent, settings.snapshot.contentIndexingEnabled {
            contentSearchUnavailable = false
            let keyword = searchInput.keyword
            submittedContentKeyword = keyword
            contentKeyword = keyword
            isContentSearch = true
            performContentSearch(keyword)
        } else if isSubmitContent {
            isContentSearch = true
            contentSearchUnavailable = true
            contentKeyword = currentContentSearchKeyword()
            contentByPath = [:]
            totalMatches = 0
            resultLimitReached = false
            queryTimeMs = 0
        } else {
            isContentSearch = false
            contentSearchUnavailable = false
            contentByPath = [:]
            performSearch(searchText)
        }
        scheduleHistoryRecord()
    }

    private func composedQuery(for keyword: String) -> String {
        var query = searchOptions.buildQuery(keyword)
        var filterTokens = advancedFilters.queryTokens
        if let token = quickFilter.queryToken {
            filterTokens.insert(token, at: 0)
        }
        for token in filterTokens {
            query = query.trimmingCharacters(in: .whitespacesAndNewlines)
            query = query.isEmpty ? token : "\(query) \(token)"
        }
        return query
    }

    private func filteredByPath(_ items: [FileItem]) -> [FileItem] {
        let needle = pathFilter.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !needle.isEmpty else { return items }
        return items.filter { $0.fullPath.localizedCaseInsensitiveContains(needle) }
    }

    private func filteredByQuickFilter(_ items: [FileItem]) -> [FileItem] {
        switch quickFilter {
        case .all:
            return items
        case .files:
            return items.filter { $0.isRegularFile || $0.isApplication }
        case .folders:
            return items.filter(\.isFolder)
        case .documents:
            let exts: Set<String> = ["pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "md", "rtf", "pages", "numbers", "key"]
            return items.filter { exts.contains($0.fileExtension) }
        case .images:
            let exts: Set<String> = ["jpg", "jpeg", "png", "gif", "bmp", "tiff", "webp", "svg", "heic", "heif"]
            return items.filter { exts.contains($0.fileExtension) }
        case .code:
            let exts: Set<String> = ["swift", "h", "m", "mm", "cpp", "c", "hpp", "rs", "go", "py", "js", "ts", "tsx", "jsx", "java", "kt", "rb", "php", "sh", "zsh", "json", "xml", "yml", "yaml", "toml", "sql", "css", "scss", "html"]
            return items.filter { exts.contains($0.fileExtension) }
        case .archives:
            let exts: Set<String> = ["zip", "rar", "7z", "tar", "gz", "bz2", "xz", "tgz", "zst", "lz4"]
            return items.filter { exts.contains($0.fileExtension) }
        }
    }

    private func rerunCurrentSearch() {
        if isContentSearch {
            refreshContentSearch()
            return
        }
        searchTask?.cancel()
        recentTask?.cancel()
        searchGeneration &+= 1
        bridge.cancelSession(sessionId)
        updateHighlightHints()
        if searchText.isEmpty {
            if advancedFilters.activeFilterCount > 0 {
                showingRecent = false
                performSearch(searchText)
            } else if settings.snapshot.startupDisplayMode == .recent {
                loadRecentFiles()
            } else {
                cachedResults = []
                sourceItems = []
                cachedItems = []
                loadedCount = 0
                displayItems = []
                showingRecent = false
                totalMatches = 0
                resultLimitReached = false
                queryTimeMs = 0
                clearSelection()
            }
        } else {
            performSearch(searchText)
        }
    }
}
