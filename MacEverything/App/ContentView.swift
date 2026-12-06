import SwiftUI
import Quartz

private struct SearchModeButtonStyle: ButtonStyle {
    let color: Color
    @State private var isHovered = false

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .foregroundStyle(color)
            .background {
                RoundedRectangle(cornerRadius: 8)
                    .fill(color.opacity(configuration.isPressed ? 0.24 : (isHovered ? 0.17 : 0.09)))
            }
            .overlay {
                RoundedRectangle(cornerRadius: 8)
                    .strokeBorder(color.opacity(isHovered || configuration.isPressed ? 0.7 : 0.35))
            }
            .contentShape(RoundedRectangle(cornerRadius: 8))
            .scaleEffect(configuration.isPressed ? 0.96 : 1)
            .onHover { isHovered = $0 }
            .animation(.easeOut(duration: 0.12), value: isHovered)
            .animation(.easeOut(duration: 0.12), value: configuration.isPressed)
    }
}

struct ContentView: View {
    @StateObject private var viewModel: SearchViewModel

    init(initialMode: SearchMode? = nil) {
        _viewModel = StateObject(wrappedValue: SearchViewModel(initialMode: initialMode))
    }
    @StateObject private var columnLayout = ResultColumnLayout()
    @ObservedObject private var service = SearchServiceModel.shared
    @ObservedObject private var searchOptions = SearchOptions.shared
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var theme: ThemeManager
    @State private var scrollViewID = 0
    @State private var hostWindow: NSWindow?
    @FocusState private var isSearchFieldFocused: Bool
    @State private var resultListFocused = false
    @State private var showPathFilter = false
    @State private var showingExport = false
    @State private var searchFieldFocusRequest = 0
    @State private var gridWidth: CGFloat = 800
    @State private var resultAreaWidth: CGFloat = 800
    @State private var inspectorVisibilityOverride: Bool?

    private var searchModeColor: Color {
        viewModel.isContentSearch ? .purple : .blue
    }

    private var searchModeButton: some View {
        Button {
            changeSearchMode(viewModel.searchInput.mode == .content ? .filename : .content)
        } label: {
            ZStack {
                Path { path in
                    path.move(to: CGPoint(x: 19, y: 38))
                    path.addLine(to: CGPoint(x: 38, y: 19))
                }
                .stroke(lineWidth: 1)
                .opacity(0.45)
                Image(systemName: "magnifyingglass")
                    .font(.system(size: viewModel.isContentSearch ? 11 : 23, weight: .medium))
                    .offset(x: viewModel.isContentSearch ? 12 : -4,
                            y: viewModel.isContentSearch ? 12 : -4)
                    .opacity(viewModel.isContentSearch ? 0.65 : 1)
                Image(systemName: "doc.text")
                    .font(.system(size: viewModel.isContentSearch ? 23 : 11, weight: .medium))
                    .offset(x: viewModel.isContentSearch ? -4 : 12,
                            y: viewModel.isContentSearch ? -4 : 12)
                    .opacity(viewModel.isContentSearch ? 1 : 0.65)
            }
            .frame(width: 42, height: 42)
        }
        .buttonStyle(SearchModeButtonStyle(color: searchModeColor))
        .help(viewModel.isContentSearch
              ? L10n.tr("Searching file contents. Click to search filenames; right-click for settings.")
              : L10n.tr("Searching filenames. Click to search file contents; right-click for settings."))
        .accessibilityLabel(L10n.tr("Switch Search Mode"))
        .accessibilityValue(viewModel.searchInput.mode.title)
        .accessibilityIdentifier("searchModeButton")
        .contextMenu {
            ForEach(SearchMode.allCases) { mode in
                Button {
                    changeSearchMode(mode)
                } label: {
                    if viewModel.searchInput.mode == mode {
                        Label(mode.title, systemImage: "checkmark")
                    } else {
                        Text(mode.title)
                    }
                }
            }
            Divider()
            Button(L10n.tr("Open Content Search Settings")) {
                GeneralSettingsWindowController.shared.showContentSettings()
            }
            Button(L10n.tr("Shortcut Settings...")) {
                ShortcutSettingsWindowController.shared.showWindow()
            }
        }
    }

    private func changeSearchMode(_ mode: SearchMode) {
        viewModel.setSearchMode(mode)
        searchFieldFocusRequest += 1
    }

    private var searchLayout: some View {
        VStack(spacing: 0) {
            WindowReader { window in
                hostWindow = window
                viewModel.registerActiveWindow(window)
                if SearchWindowSupport.isSearchWindow(window) {
                    window.delegate = NSApp.delegate as? NSWindowDelegate
                }
                updateSearchWindowTitle()
            }
            .frame(width: 0, height: 0)

            // Permission banner
            PermissionView()

            // Search bar (Alfred-style)
            HStack(spacing: 12) {
                searchModeButton
                HighlightedSearchField(
                    text: $viewModel.searchText,
                    placeholder: viewModel.isContentSearch
                        ? L10n.tr(settings.contentSearchIncludesFilenames
                                  ? "Search filenames and indexed contents…"
                                  : "Search indexed file contents…")
                        : L10n.tr("Search filenames…"),
                    ghostSuggestion: viewModel.ghostSuggestion,
                    isFocused: $isSearchFieldFocused,
                    onTab: {
                        if viewModel.searchInput.mode == .filename, viewModel.ghostSuggestion != nil {
                            viewModel.acceptGhostSuggestion()
                            return true
                        }
                        return false
                    },
                    onSubmit: {
                        viewModel.submitSearch()
                    },
                    onF2: {
                        viewModel.requestRenameForSelected()
                    },
                    onArrowDown: {
                        guard !viewModel.displayItems.isEmpty else { return false }
                        resultListFocused = true
                        return true
                    },
                    onEscape: {
                        handleEscape()
                    },
                    focusRequest: searchFieldFocusRequest
                )
                .frame(height: 34)
                .onChange(of: viewModel.searchText) {
                    viewModel.onSearchTextChanged()
                    updateSearchWindowTitle()
                }
                if viewModel.isContentSearch {
                    Toggle(L10n.tr("Include filenames"), isOn: $settings.contentSearchIncludesFilenames)
                        .toggleStyle(.checkbox)
                        .controlSize(.small)
                        .font(.caption)
                        .fixedSize()
                        .help(L10n.tr("Combines matches from indexed file contents and filenames. Each uses its configured search folders."))
                        .accessibilityLabel(L10n.tr("Also match filenames in content search"))
                        .accessibilityIdentifier("contentSearchIncludesFilenamesToggle")
                } else {
                    SearchOptionBadges(options: searchOptions)
                }
                Button {
                    NSApp.activate(ignoringOtherApps: true)
                    GeneralSettingsWindowController.shared.showWindow()
                } label: {
                    Image(systemName: "gearshape")
                        .font(.system(size: 17))
                        .foregroundColor(.secondary)
                }
                .buttonStyle(.plain)
                .help(L10n.tr("Settings..."))
                .accessibilityLabel(L10n.tr("Settings..."))
                if !viewModel.searchText.isEmpty {
                    Button {
                        viewModel.searchText = ""
                        // H-8: .onChange(of: searchText) will trigger onSearchTextChanged() automatically
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 18))
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                    .accessibilityIdentifier("clearButton")
                }
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 12)
            .background(.ultraThinMaterial)
            .cornerRadius(10)
            .overlay(
                RoundedRectangle(cornerRadius: 10)
                    .stroke(searchModeColor, lineWidth: 2)
            )
            .padding(.horizontal, 8)
            .padding(.top, 8)

            if viewModel.isContentSearch && service.isContentIndexing {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.tr("Content index is building..."))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Spacer()
                    Button(L10n.tr("Index Scope…")) {
                        GeneralSettingsWindowController.shared.showContentSettings()
                    }
                    .buttonStyle(.borderless)
                }
                .padding(.horizontal, 16)
                .padding(.vertical, 6)
            }

            Group {
                QuickFilterBar(
                    quickFilter: $viewModel.quickFilter,
                    pathFilter: $viewModel.pathFilter,
                    showPathFilter: $showPathFilter,
                    displayControlsDisabled: service.isScanning || viewModel.displayItems.isEmpty,
                    inspectorVisible: inspectorIsVisible(for: resultAreaWidth),
                    toggleInspector: toggleInspector
                )
                .padding(.horizontal, 8)
                .padding(.vertical, 6)
            }

            Divider()

            GeometryReader { proxy in
                HStack(spacing: 0) {
                    VStack(spacing: 0) {
            // Results list
            if service.startupFailed {
                VStack(spacing: 12) {
                    Spacer()
                    Image(systemName: "exclamationmark.shield.fill")
                        .font(.system(size: 40))
                        .foregroundColor(.red)
                    Text(L10n.tr("Search Service Unavailable"))
                        .font(.headline)
                    Text(service.startupFailureReason)
                        .font(.callout)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 32)
                    Text(L10n.tr("Resolve the reported issue, then retry the index."))
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 32)
                    Button(L10n.tr("Retry")) {
                        SearchServiceModel.shared.startIncremental()
                    }
                    .padding(.top, 8)
                    Spacer()
                }
            } else if service.isScanning {
                VStack(spacing: 12) {
                    Spacer()
                    ProgressView()
                        .controlSize(.large)
                    Text(L10n.tr("Indexing files... %d items scanned", Int(service.scannedCount)))
                        .font(.callout)
                        .foregroundColor(.secondary)
                    Spacer()
                }
            } else if viewModel.isContentSearch && (viewModel.contentSearchUnavailable || viewModel.contentKeyword.isEmpty || viewModel.displayItems.isEmpty || viewModel.contentQueryState == .tooShort || viewModel.contentQueryState == .awaitingSubmit) {
                // Content search empty states
                if viewModel.contentSearchUnavailable {
                    VStack(spacing: 8) {
                        Spacer()
                        Image(systemName: "text.magnifyingglass")
                            .font(.system(size: 36))
                            .foregroundColor(.secondary.opacity(0.5))
                        Text(L10n.tr("Content indexing is disabled"))
                            .font(.headline)
                        Text(L10n.tr("Enable text content indexing in Settings to use content search."))
                            .font(.caption)
                            .foregroundColor(.secondary)
                        Button(L10n.tr("Open Content Search Settings")) {
                            GeneralSettingsWindowController.shared.showContentSettings()
                        }
                        Spacer()
                    }
                } else if viewModel.contentQueryState == .tooShort {
                    VStack(spacing: 8) {
                        Spacer()
                        Text(L10n.tr("Short content keywords are disabled. Enable them in Search settings or enter a longer keyword."))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else if viewModel.contentQueryState == .awaitingSubmit {
                    VStack {
                        Spacer()
                        Text(L10n.tr("Press Return to search file contents"))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else if viewModel.contentQueryState == .updatingIndex {
                    VStack(spacing: 8) {
                        Spacer()
                        Text(L10n.tr("The search index is updating."))
                            .foregroundColor(.secondary)
                        Button(L10n.tr("Retry Search")) { viewModel.submitSearch() }
                        Spacer()
                    }
                } else if viewModel.contentQueryState.isSearching && viewModel.displayItems.isEmpty {
                    VStack(spacing: 8) {
                        Spacer()
                        ProgressView()
                        Text(L10n.tr("Searching file contents..."))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else if viewModel.displayItems.isEmpty && !viewModel.contentKeyword.isEmpty && service.scanComplete {
                    VStack(spacing: 8) {
                        Spacer()
                        if service.isContentIndexing {
                            ProgressView()
                                .controlSize(.large)
                                .padding(.bottom, 4)
                            Text(L10n.tr("Content index is building..."))
                                .font(.headline)
                                .foregroundColor(.orange)
                            if let progress = service.contentIndexProgress {
                                Text(L10n.tr("Indexed %d / %d files", Int(progress.indexed), Int(progress.total)))
                                    .font(.subheadline)
                                    .foregroundColor(.secondary)
                            }
                            Text(L10n.tr("Search results will appear after indexing completes"))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        } else {
                            Image(systemName: "doc.text.magnifyingglass")
                                .font(.system(size: 36))
                                .foregroundColor(.secondary.opacity(0.5))
                                .padding(.bottom, 4)
                            Text(L10n.tr(settings.contentSearchIncludesFilenames ? "No results found" : "No content matches found"))
                                .foregroundColor(.secondary)
                            if viewModel.quickFilter != .all || viewModel.advancedFilters.activeFilterCount > 0 || !viewModel.pathFilter.isEmpty {
                                Button(L10n.tr("Clear Filters")) {
                                    viewModel.quickFilter = .all
                                    viewModel.advancedFilters = AdvancedFilterState()
                                    viewModel.pathFilter = ""
                                }
                            } else {
                                Button(L10n.tr("Check Index Scope")) {
                                    GeneralSettingsWindowController.shared.showContentSettings()
                                }
                            }
                            if service.contentIndexedCount == 0 {
                                Text(L10n.tr("No files indexed. Configure folders and file types in Content Search settings."))
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        Spacer()
                    }
                } else if viewModel.contentKeyword.isEmpty {
                    VStack {
                        Spacer()
                        Text(L10n.tr("Enter a keyword to search indexed file contents"))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                }
            } else if viewModel.displayItems.isEmpty && !viewModel.searchText.isEmpty && service.scanComplete {
                VStack {
                    Spacer()
                    Text(L10n.tr("No results found"))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("noResultsLabel")
                    Spacer()
                }
            } else {
                if viewModel.isContentSearch && viewModel.contentQueryState.isSearching {
                    HStack(spacing: 6) {
                        ProgressView().controlSize(.small)
                        Text(L10n.tr("Searching... Previous results are shown until the search finishes."))
                            .font(.caption).foregroundColor(.secondary)
                        Spacer()
                    }
                    .padding(.horizontal, 12).padding(.vertical, 6)
                }
                if viewModel.showingRecent && !viewModel.displayItems.isEmpty {
                    HStack {
                        HStack(spacing: 4) {
                            Image(systemName: "clock")
                            Text(L10n.tr("Recent Files"))
                                .font(.callout)
                                .fontWeight(.medium)
                        }
                        .foregroundColor(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(
                            RoundedRectangle(cornerRadius: 5)
                                .fill(Color.orange)
                        )
                        Spacer()
                    }
                    .padding(.horizontal, 12)
                    .padding(.vertical, 4)
                }

                if !viewModel.displayItems.isEmpty {
                    if settings.resultDisplayMode == .list {
                        ResultHeaderView(viewModel: viewModel)
                            .environmentObject(columnLayout)
                            .padding(.horizontal, 8)
                    }
                }

                ScrollViewReader { scrollProxy in
                    let selectedItems = viewModel.selectedItemsInDisplayOrder()
                    ScrollView {
                        if settings.resultDisplayMode == .list {
                        LazyVStack(spacing: 0) {
                            ForEach(Array(viewModel.displayItems.enumerated()), id: \.element.id) { index, item in
                                ResultRow(
                                    item: item,
                                    hints: viewModel.contentSnippet(for: item) != nil ? [] : viewModel.highlightHints,
                                    isSelected: viewModel.selectedItemIDs.contains(item.id),
                                    requestedRename: viewModel.renameRequestedItemID == item.id,
                                    selectedItems: selectedItems,
                                    onSelect: { extending, toggling in
                                        viewModel.select(item, extending: extending, toggling: toggling)
                                        resultListFocused = true
                                        isSearchFieldFocused = false
                                    },
                                    onRenameComplete: {
                                        viewModel.renameRequestedItemID = nil
                                    },
                                    onRenameSuccess: { oldID, newName in
                                        viewModel.updateItemName(oldID: oldID, newName: newName)
                                    },
                                    onDeleteItems: { ids in
                                        for id in ids {
                                            viewModel.removeItemFromResults(id: id)
                                        }
                                    },
                                    contentSnippet: viewModel.contentSnippet(for: item),
                                    contentHints: viewModel.highlightHints,
                                    isAlternate: !index.isMultiple(of: 2)
                                )
                                    .environmentObject(columnLayout)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                                    .id(item.id)
                            }
                            if viewModel.hasMoreResults {
                                LoadingMoreResultsFooter(onAppear: viewModel.loadMore)
                            }
                        }
                        } else {
                        let cellWidth = settings.gridIconSize + 24
                        let columns = max(1, Int(floor(max(1, gridWidth - 16) / cellWidth)))
                        LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 8), count: columns), spacing: 8) {
                            ForEach(viewModel.displayItems) { item in
                                ResultGridCell(
                                    item: item,
                                    hints: viewModel.contentSnippet(for: item) != nil ? [] : viewModel.highlightHints,
                                    isSelected: viewModel.selectedItemIDs.contains(item.id),
                                    selectedItems: selectedItems,
                                    onSelect: { extending, toggling in
                                        viewModel.select(item, extending: extending, toggling: toggling)
                                        resultListFocused = true
                                        isSearchFieldFocused = false
                                    },
                                    onDeleteItems: { ids in
                                        for id in ids {
                                            viewModel.removeItemFromResults(id: id)
                                        }
                                    },
                                    contentSnippet: viewModel.contentSnippet(for: item),
                                    contentHints: viewModel.highlightHints
                                )
                                .id(item.id)
                            }
                        }
                        .padding(.horizontal, 8)
                        .padding(.vertical, 8)
                        .background(
                            GeometryReader { proxy in
                                Color.clear
                                    .onAppear { gridWidth = proxy.size.width }
                                    .onChange(of: proxy.size.width) { gridWidth = proxy.size.width }
                            }
                        )
                        .onChange(of: columns) { viewModel.gridColumnCount = columns }
                        .onAppear { viewModel.gridColumnCount = columns }
                        if viewModel.hasMoreResults {
                            LoadingMoreResultsFooter(onAppear: viewModel.loadMore)
                        }
                        }
                    }
                    .id(scrollViewID)
                    .accessibilityIdentifier(viewModel.isContentSearch ? "contentResultsList" : "fileResultsList")
                    .animation(.easeInOut(duration: 0.25), value: viewModel.showingRecent)
                    .background(
                        ResultListKeyHandler(
                            viewModel: viewModel,
                            wantsFocus: $resultListFocused,
                            onReturnFocusToSearch: {
                                resultListFocused = false
                                isSearchFieldFocused = true
                            },
                            onEscape: {
                                handleEscape()
                            },
                            onForwardCharacter: { chars in
                                resultListFocused = false
                                viewModel.searchText += chars
                                isSearchFieldFocused = true
                            }
                        )
                        .frame(width: 0, height: 0)
                    )
                    .onChange(of: viewModel.scrollTargetItemID) {
                        if let id = viewModel.scrollTargetItemID {
                            scrollProxy.scrollTo(id, anchor: .center)
                        }
                    }
                }
            }
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)

                    if inspectorIsVisible(for: proxy.size.width) {
                        Divider()
                        FileInspectorPanel(
                            items: selectedInspectorItems,
                            onRename: viewModel.updateItemName,
                            onRemoveItems: { ids in
                                for id in ids {
                                    viewModel.removeItemFromResults(id: id)
                                }
                            }
                        )
                        .transition(.move(edge: .trailing).combined(with: .opacity))
                    }
                }
                .onAppear { resultAreaWidth = proxy.size.width }
                .onChange(of: proxy.size.width) { resultAreaWidth = proxy.size.width }
                .animation(.easeInOut(duration: 0.18), value: inspectorIsVisible(for: proxy.size.width))
            }

            Divider()
            SearchStatusBar(viewModel: viewModel, showingExport: $showingExport)
        }
        .frame(minWidth: 760, minHeight: 400)
        .background(theme.resolvedBackgroundColor)
    }

    private var modeBinding: Binding<SearchMode> {
        Binding(get: { viewModel.searchInput.mode }, set: { changeSearchMode($0) })
    }

    private var searchScene: some View {
        searchLayout
        .focusedSceneValue(\.searchMode, modeBinding)
        .focusedSceneValue(\.exportSearchResults) {
            if viewModel.canExportSearchResults { showingExport = true }
        }
        .focusedSceneValue(\.canExportSearchResults, viewModel.canExportSearchResults)
        .focusedSceneValue(\.toggleInformationPanel, toggleInspector)
        .focusedSceneValue(\.informationPanelVisible, inspectorIsVisible(for: resultAreaWidth))
    }

    var body: some View {
        searchScene
        .onAppear {
            viewModel.onSearchTextChanged()
            updateSearchWindowTitle()
        }
        .onDisappear {
            if let window = hostWindow {
                viewModel.unregisterActiveWindow(window)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: .clearContentIndex)) { _ in
            viewModel.clearContentResults()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchServiceDidRefresh)) { _ in
            viewModel.refreshForServiceUpdate()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchWindowDidRestore)) { notification in
            guard let window = notification.object as? NSWindow,
                  hostWindow === window else { return }
            restoreSearchFocus()
        }
        .onChange(of: settings.contentSearchIncludesFilenames) {
            viewModel.onContentFilenameMatchingChanged()
        }
        .onChange(of: settings.allowShortContentQueries) {
            if viewModel.isContentSearch { viewModel.onSearchTextChanged() }
        }
        .onChange(of: settings.contentIndexingEnabled) {
            viewModel.onSearchTextChanged()
        }
        .onChange(of: viewModel.quickFilter) {
            viewModel.onQuickFilterChanged()
        }
        .onChange(of: viewModel.pathFilter) {
            viewModel.onPathFilterChanged()
        }
        .onChange(of: settings.inspectorDisplayMode) {
            inspectorVisibilityOverride = nil
        }
        .onChange(of: viewModel.advancedFilters) { oldValue, newValue in
            viewModel.onAdvancedFiltersChanged(from: oldValue, to: newValue)
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            viewModel.onWindowFocusChanged(true)
            restoreSearchFocus()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didResignActiveNotification)) { _ in
            viewModel.onWindowFocusChanged(false)
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didDeminiaturizeNotification)) { _ in
            restoreSearchInteraction()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didBecomeKeyNotification)) { notification in
            guard let window = notification.object as? NSWindow,
                  hostWindow === window else { return }
            restoreSearchFocus()
        }
    }

    private var selectedInspectorItems: [FileItem] {
        viewModel.selectedItemsInDisplayOrder()
    }

    private func inspectorIsVisible(for width: CGFloat) -> Bool {
        if let inspectorVisibilityOverride { return inspectorVisibilityOverride }
        switch settings.inspectorDisplayMode {
        case .adaptive: return width >= 1_080
        case .hidden: return false
        case .always: return true
        }
    }

    private func toggleInspector() {
        inspectorVisibilityOverride = !inspectorIsVisible(for: resultAreaWidth)
    }

    private func restoreSearchInteraction() {
        scrollViewID += 1
        restoreSearchFocus()
        viewModel.refreshAfterWindowRestore()
    }

    private func restoreSearchFocus() {
        resultListFocused = false
        isSearchFieldFocused = false
        searchFieldFocusRequest += 1
        isSearchFieldFocused = true
    }

    private func updateSearchWindowTitle() {
        guard let window = hostWindow,
              SearchWindowSupport.isSearchWindow(window) else { return }
        SearchWindowSupport.updateTitle(window, searchText: viewModel.searchText)
    }

    private func handleEscape() {
        if QLPreviewPanel.sharedPreviewPanelExists() && QLPreviewPanel.shared().isVisible {
            QLPreviewPanel.shared().orderOut(nil)
            if resultListFocused {
                resultListFocused = false
                isSearchFieldFocused = true
            }
            return
        }
        if resultListFocused {
            resultListFocused = false
            isSearchFieldFocused = true
            return
        }
        if !viewModel.searchText.isEmpty {
            viewModel.searchText = ""
            return
        }
        NSApp.hide(nil)
    }
}

private struct SearchStatusBar: View {
    @ObservedObject var viewModel: SearchViewModel
    @Binding var showingExport: Bool
    @ObservedObject private var service = SearchServiceModel.shared
    @State private var showingAdvancedFilters = false

    var body: some View {
        let advancedFiltersDisabled = !service.scanComplete

        HStack(spacing: 8) {
            HStack(spacing: 8) {
                if service.startupFailed {
                    Image(systemName: "exclamationmark.shield.fill")
                        .foregroundColor(.red)
                    Text(service.startupFailureReason.isEmpty
                         ? L10n.tr("Search service unavailable")
                         : service.startupFailureReason)
                        .foregroundColor(.red)
                        .fontWeight(.medium)
                } else if service.isScanning {
                    ProgressView()
                        .controlSize(.small)
                    Text(L10n.tr("Scanning... %d items scanned", Int(service.scannedCount)))
                        .foregroundColor(.secondary)
                } else if service.scanComplete {
                    if service.isSyncing {
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Syncing..."))
                            .foregroundColor(.orange)
                    } else if service.isMonitoring {
                        Circle()
                            .fill(.green)
                            .frame(width: 6, height: 6)
                        Text(L10n.tr("Live"))
                            .foregroundColor(.green)
                            .fontWeight(.medium)
                    }

                    Text(L10n.tr("%d indexed items (memory %@)",
                                 Int(service.totalRecords),
                                 formattedIndexMemory(service.indexMemoryBytes)))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("indexedCount")
                        .help(L10n.tr("Includes items in the filename and content search scopes."))

                    if service.isContentIndexing, let progress = service.contentIndexProgress {
                        separator
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Content indexing %d/%d", Int(progress.indexed), Int(progress.total)))
                            .foregroundColor(.orange)
                    }

                    if viewModel.isContentSearch && viewModel.contentQueryState.isSearching {
                        separator
                        ProgressView().controlSize(.small)
                        Text(L10n.tr("Searching file contents..."))
                            .foregroundColor(.secondary)
                    } else if viewModel.totalMatches > 0 &&
                                (!viewModel.isContentSearch || viewModel.contentQueryState == .complete) {
                        separator
                        resultSummary
                            .foregroundColor(.secondary)
                            .accessibilityIdentifier("matchCount")
                        separator
                        Text(String(format: "%.1fms", viewModel.queryTimeMs))
                            .foregroundColor(.secondary)
                    }
                }
            }
            .lineLimit(1)
            .layoutPriority(1)

            Spacer(minLength: 8)

            HStack(spacing: 4) {
                Button {
                    showingExport.toggle()
                } label: {
                    Label(L10n.tr("Export"), systemImage: "square.and.arrow.down")
                        .frame(height: 22)
                }
                .buttonStyle(.borderless)
                .help(L10n.tr("Export Search Results"))
                .disabled(!viewModel.canExportSearchResults)
                .popover(isPresented: $showingExport, arrowEdge: .bottom) {
                    SearchResultExportPopover(viewModel: viewModel)
                }

                Divider()
                    .frame(height: 16)
                    .padding(.horizontal, 4)

                Text(L10n.tr("Advanced Filters"))
                    .foregroundColor(advancedFiltersDisabled
                                     ? Color.secondary.opacity(0.5)
                                     : Color.secondary)
                    .lineLimit(1)

                Button {
                    showingAdvancedFilters.toggle()
                } label: {
                    HStack(spacing: 3) {
                        Image(systemName: viewModel.advancedFilters.activeFilterCount > 0
                              ? "line.3.horizontal.decrease.circle.fill"
                              : "line.3.horizontal.decrease.circle")
                        if viewModel.advancedFilters.activeFilterCount > 0 {
                            Text("\(viewModel.advancedFilters.activeFilterCount)")
                                .font(.caption2.monospacedDigit())
                        }
                    }
                    .foregroundColor(advancedFiltersDisabled
                                     ? Color.secondary.opacity(0.5)
                                     : (viewModel.advancedFilters.activeFilterCount > 0 ? .accentColor : .secondary))
                    .frame(width: 36, height: 22)
                }
                .buttonStyle(.borderless)
                .help(L10n.tr("File Size and Modified Date Filters"))
                .accessibilityLabel(L10n.tr("File Size and Modified Date Filters"))
                .accessibilityValue(Text(L10n.tr("%d active filters", viewModel.advancedFilters.activeFilterCount)))
                .popover(isPresented: $showingAdvancedFilters, arrowEdge: .bottom) {
                    AdvancedFilterPopover(viewModel: viewModel)
                }
            }
            .disabled(advancedFiltersDisabled)
            .fixedSize(horizontal: true, vertical: false)
        }
        .font(.callout)
        .padding(.horizontal, 12)
        .padding(.vertical, 4)
        .frame(minHeight: 30)
        .background(Color(nsColor: .controlBackgroundColor))
    }

    @ViewBuilder
    private var resultSummary: some View {
        if viewModel.isContentSearch {
            Text(viewModel.resultLimitReached
                 ? L10n.tr("Result %d, total results limited to %d; add search terms.",
                           viewModel.contentResults.count, viewModel.effectiveMaxResults)
                 : L10n.tr("Showing %d of %d results",
                           viewModel.contentResults.count, viewModel.totalMatches))
        } else {
            Text(viewModel.resultLimitReached
                 ? L10n.tr("Result %d, total results limited to %d; add search terms.",
                           viewModel.displayItems.count, viewModel.effectiveMaxResults)
                 : L10n.tr("Showing %d of %d results", viewModel.displayItems.count, viewModel.totalMatches))
        }
    }

    private var separator: some View {
        Text("·").foregroundColor(.secondary)
    }

    private func formattedIndexMemory(_ bytes: UInt64) -> String {
        L10n.formatByteCount(bytes, style: .memory)
    }
}

private struct AdvancedFilterPopover: View {
    @ObservedObject var viewModel: SearchViewModel
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(L10n.tr("Advanced Filters"))
                .font(.headline)

            filterPicker(
                title: L10n.tr("File Size"),
                selection: $viewModel.advancedFilters.fileSize,
                options: AdvancedFileSizeFilter.allCases
            )

            if viewModel.advancedFilters.fileSize == .custom {
                HStack(spacing: 8) {
                    Text(L10n.tr("From"))
                    TextField("", value: $viewModel.advancedFilters.customMinimumSizeMB, format: .number)
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 64)
                    Text("MB")
                        .foregroundColor(.secondary)
                    Text(L10n.tr("To"))
                    TextField("", value: $viewModel.advancedFilters.customMaximumSizeMB, format: .number)
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 64)
                    Text("MB")
                        .foregroundColor(.secondary)
                }
            }

            Divider()

            filterPicker(
                title: L10n.tr("Modified Date"),
                selection: $viewModel.advancedFilters.modifiedDate,
                options: AdvancedModifiedDateFilter.allCases
            )

            if viewModel.advancedFilters.modifiedDate == .custom {
                VStack(alignment: .leading, spacing: 8) {
                    DatePicker(L10n.tr("From"),
                               selection: $viewModel.advancedFilters.customModifiedFrom,
                               displayedComponents: .date)
                        .environment(\.locale, L10n.formattingLocale)
                    DatePicker(L10n.tr("To"),
                               selection: $viewModel.advancedFilters.customModifiedTo,
                               displayedComponents: .date)
                        .environment(\.locale, L10n.formattingLocale)
                }
            }

            Divider()

            HStack {
                Spacer()
                Button(L10n.tr("Clear Filters")) {
                    viewModel.clearAdvancedFilters()
                }
                .disabled(viewModel.advancedFilters.activeFilterCount == 0)
            }
        }
        .padding(14)
        .frame(width: 320)
    }

    private func filterPicker<Option: Hashable & Identifiable>(
        title: String,
        selection: Binding<Option>,
        options: [Option]
    ) -> some View where Option.ID == String {
        HStack {
            Text(title)
            Spacer()
            Picker("", selection: selection) {
                ForEach(options) { option in
                    Text(optionTitle(option)).tag(option)
                }
            }
            .id(settings.language)
            .labelsHidden()
            .pickerStyle(.menu)
            .frame(width: 160)
        }
    }

    private func optionTitle<Option>(_ option: Option) -> String {
        if let size = option as? AdvancedFileSizeFilter { return size.title }
        if let date = option as? AdvancedModifiedDateFilter { return date.title }
        return ""
    }
}

private extension AdvancedFileSizeFilter {
    var title: String {
        switch self {
        case .any: return L10n.tr("Any Size")
        case .underOneMB: return L10n.tr("Under 1 MB")
        case .oneToHundredMB: return L10n.tr("1–100 MB")
        case .overHundredMB: return L10n.tr("Over 100 MB")
        case .custom: return L10n.tr("Custom...")
        }
    }
}

private extension AdvancedModifiedDateFilter {
    var title: String {
        switch self {
        case .any: return L10n.tr("Any Date")
        case .today: return L10n.tr("Today")
        case .lastSevenDays: return L10n.tr("Last 7 Days")
        case .lastThirtyDays: return L10n.tr("Last 30 Days")
        case .custom: return L10n.tr("Custom...")
        }
    }
}

private struct WindowReader: NSViewRepresentable {
    var onWindowChange: (NSWindow) -> Void

    final class Coordinator {
        weak var lastWindow: NSWindow?
    }

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSView {
        let view = NSView(frame: .zero)
        DispatchQueue.main.async {
            if let window = view.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
        return view
    }

    func updateNSView(_ nsView: NSView, context: Context) {
        DispatchQueue.main.async {
            if let window = nsView.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
    }
}

private struct ResultDisplayModeSwitcher: View {
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        Picker(L10n.tr("Display Mode"), selection: $settings.resultDisplayMode) {
            Image(systemName: "list.bullet").tag(ResultDisplayMode.list)
            Image(systemName: "square.grid.2x2").tag(ResultDisplayMode.grid)
        }
        .pickerStyle(.segmented)
        .labelsHidden()
        .help(L10n.tr("Display Mode"))
        .accessibilityIdentifier("resultDisplayModeSwitcher")
    }
}

private struct ResultDisplayControls: View {
    let isDisabled: Bool
    var showsSlider = true
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        HStack(spacing: 8) {
            ResultDisplayModeSwitcher()
                .disabled(isDisabled)

            if showsSlider {
                Divider()
                    .frame(height: 18)
                Image(systemName: "square.grid.3x3")
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
                Slider(
                    value: settings.gridIconSizeLevelBinding,
                    in: 0...Double(AppSettings.gridIconSizes.count - 1),
                    step: 1
                )
                    .controlSize(.small)
                    .frame(width: 80)
                    .help(L10n.tr("Thumbnail Size"))
                    .accessibilityLabel(L10n.tr("Thumbnail Size"))
                    .accessibilityValue(Text("\(Int(settings.gridIconSize)) pt"))
                    .accessibilityIdentifier("gridIconSizeSlider")
                    .disabled(isDisabled || settings.resultDisplayMode != .grid)
                Image(systemName: "square.grid.2x2")
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
            }
        }
    }
}

private struct LoadingMoreResultsFooter: View {
    let onAppear: () -> Void

    var body: some View {
        HStack {
            Spacer()
            ProgressView()
                .controlSize(.small)
            Text(L10n.tr("Loading more results..."))
                .font(.callout)
                .foregroundColor(.secondary)
            Spacer()
        }
        .padding(.vertical, 8)
        .onAppear(perform: onAppear)
    }
}

private struct ResultHeaderView: View {
    @ObservedObject var viewModel: SearchViewModel
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var columnLayout: ResultColumnLayout

    var body: some View {
        GeometryReader { proxy in
            let widths = columnLayout.resolvedWidths(
                showPath: settings.showPath,
                showExtension: settings.showExtension,
                showSize: settings.showSize,
                showModifiedDate: settings.showModifiedDate,
                availableWidth: proxy.size.width
            )

            HStack(spacing: 0) {
                columnButton(L10n.tr("Name"), field: .name, width: widths.name)
                    .resizableColumn(width: $columnLayout.nameWidth,
                                     range: ResultColumnLayout.nameWidthRange)

                if settings.showPath {
                    columnSeparator
                    columnButton(L10n.tr("Path"), field: .path, width: widths.path)
                        .resizableColumn(width: $columnLayout.pathWidth,
                                         range: ResultColumnLayout.pathWidthRange)
                }

                if settings.showExtension {
                    columnSeparator
                    columnButton(L10n.tr("Ext"), field: .ext, width: widths.ext)
                        .resizableColumn(width: $columnLayout.extWidth,
                                         range: ResultColumnLayout.extWidthRange)
                }

                if settings.showSize {
                    columnSeparator
                    columnButton(L10n.tr("Size"), field: .size, width: widths.size, alignment: .trailing)
                        .resizableColumn(width: $columnLayout.sizeWidth,
                                         range: ResultColumnLayout.sizeWidthRange)
                }

                if settings.showModifiedDate {
                    columnSeparator
                    columnButton(L10n.tr("Modified Date"), field: .modified, width: widths.modified)
                        .resizableColumn(width: $columnLayout.modifiedWidth,
                                         range: ResultColumnLayout.modifiedWidthRange)
                }
            }
            .padding(.horizontal, 6)
        }
        .frame(height: 22)
        .background(Color(nsColor: .controlBackgroundColor))
        .overlay(alignment: .bottom) {
            Rectangle()
                .fill(Color(nsColor: .separatorColor).opacity(0.6))
                .frame(height: 1)
        }
    }

    private var columnSeparator: some View {
        ZStack {
            Rectangle()
                .fill(Color(nsColor: .separatorColor).opacity(0.55))
                .frame(width: 1)
                .padding(.vertical, 3)
        }
        .frame(width: 10)
    }

    @ViewBuilder
    private func columnButton(
        _ title: String,
        field: SortField,
        width: CGFloat? = nil,
        alignment: Alignment = .leading
    ) -> some View {
        Button {
            viewModel.sortBy(field)
        } label: {
            HStack(spacing: 4) {
                Text(title)
                    .lineLimit(1)
                if settings.sortField == field {
                    Image(systemName: settings.sortAscending ? "chevron.up" : "chevron.down")
                        .font(.caption2)
                }
            }
            .font(.caption)
            .foregroundColor(.secondary)
            .padding(.horizontal, 5)
            .frame(width: width, alignment: alignment)
            .frame(maxWidth: width == nil ? .infinity : nil, alignment: alignment)
            .frame(height: 22, alignment: alignment)
            .background(settings.sortField == field ? Color.accentColor.opacity(0.10) : Color.clear)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }
}

private struct QuickFilterBar: View {
    @ObservedObject private var settings = AppSettings.shared
    @Binding var quickFilter: QuickFilter
    @Binding var pathFilter: String
    @Binding var showPathFilter: Bool
    let displayControlsDisabled: Bool
    let inspectorVisible: Bool
    let toggleInspector: () -> Void

    private var pathFilterActive: Bool { showPathFilter || !pathFilter.isEmpty }

    var body: some View {
        GeometryReader { proxy in
            // Segment titles stay at their natural width. The old 280 pt cap was
            // narrower than the English and Chinese labels, so the segments overlapped.
            let width = proxy.size.width
            let base: CGFloat = 560
            let sliderExtra: CGFloat = 160
            let quickLabelExtra: CGFloat = 86
            let pathExtra: CGFloat = 150
            let displayLabelExtra: CGFloat = 72
            let showPathField = pathFilterActive || width >= base + sliderExtra + quickLabelExtra + pathExtra + displayLabelExtra
            let pathCost = showPathField ? pathExtra : 0
            let showSlider = width >= base + pathCost + sliderExtra
            let sliderCost = showSlider ? sliderExtra : 0
            let showQuickLabel = width >= base + pathCost + sliderCost + quickLabelExtra
            let showDisplayLabel = width >= base + pathCost + sliderCost + (showQuickLabel ? quickLabelExtra : 0) + displayLabelExtra

            filterBar(
                showsQuickLabel: showQuickLabel,
                showsPathField: showPathField,
                showsDisplayLabel: showDisplayLabel,
                showsSlider: showSlider
            )
            .frame(width: width, height: proxy.size.height, alignment: .center)
        }
        .frame(height: 32)
    }

    private func filterBar(showsQuickLabel: Bool, showsPathField: Bool, showsDisplayLabel: Bool, showsSlider: Bool) -> some View {
        HStack(spacing: 8) {
            if showsQuickLabel {
                Text(L10n.tr("Quick filter"))
                    .font(.callout)
                    .foregroundColor(.secondary)
                    .lineLimit(1)
                    .fixedSize()
            }

            Picker("", selection: $quickFilter) {
                ForEach(QuickFilter.allCases) { filter in
                    Text(filter.title).tag(filter)
                }
            }
            .id(settings.language)
            .pickerStyle(.segmented)
            .labelsHidden()
            .controlSize(.small)
            .fixedSize(horizontal: true, vertical: false)
            .help(L10n.tr("Quick filters"))

            Button {
                showPathFilter.toggle()
            } label: {
                Image(systemName: showsPathField ? "folder.fill" : "folder")
                    .font(.system(size: 14, weight: .medium))
            }
            .buttonStyle(.borderless)
            .fixedSize()
            .help(L10n.tr("Path filter"))

            if showsPathField {
                HStack(spacing: 6) {
                    Image(systemName: "line.3.horizontal.decrease.circle")
                        .foregroundColor(.secondary)
                    TextField(L10n.tr("Filter by path..."), text: $pathFilter)
                        .textFieldStyle(.plain)
                    Menu {
                        Button {
                            choosePathFilterFolder()
                        } label: {
                            Label(L10n.tr("Choose Folder..."), systemImage: "folder.badge.plus")
                        }
                        if !settings.recentPathFilters.isEmpty {
                            Divider()
                            ForEach(settings.recentPathFilters, id: \.self) { path in
                                Menu(path) {
                                    Button(L10n.tr("Use This Folder")) {
                                        pathFilter = path
                                        settings.recordRecentPathFilter(path)
                                    }
                                    Button(L10n.tr("Remove from Recent"), role: .destructive) {
                                        settings.removeRecentPathFilter(path)
                                    }
                                }
                            }
                        }
                    } label: {
                        Image(systemName: "folder.badge.plus")
                    }
                    .menuStyle(.borderlessButton)
                    .fixedSize()
                    .help(L10n.tr("Choose a folder or use a recent folder"))
                    if !pathFilter.isEmpty {
                        Button {
                            pathFilter = ""
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .foregroundColor(.secondary)
                        }
                        .buttonStyle(.plain)
                    }
                }
                .font(.callout)
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(
                    RoundedRectangle(cornerRadius: 6)
                        .fill(Color(nsColor: .controlBackgroundColor))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 6)
                        .stroke(Color(nsColor: .separatorColor).opacity(0.7))
                )
                .frame(minWidth: 120, idealWidth: 220, maxWidth: 300)
            }

            Spacer(minLength: 8)

            if showsDisplayLabel {
                Text(L10n.tr("Display Style"))
                    .font(.callout)
                    .foregroundColor(.secondary)
                    .lineLimit(1)
                    .fixedSize()
            }

            ResultDisplayControls(isDisabled: displayControlsDisabled, showsSlider: showsSlider)
                .fixedSize(horizontal: true, vertical: false)

            Divider()
                .frame(height: 18)
                .padding(.horizontal, 3)

            Button(action: toggleInspector) {
                Image(systemName: "sidebar.right")
                    .font(.system(size: 14, weight: .medium))
                    .foregroundColor(inspectorVisible ? .accentColor : .secondary)
                    .frame(width: 24, height: 24)
            }
            .buttonStyle(.borderless)
            .fixedSize()
            .help(L10n.tr(inspectorVisible ? "Hide Information Panel" : "Show Information Panel"))
            .accessibilityLabel(L10n.tr(inspectorVisible ? "Hide Information Panel" : "Show Information Panel"))
        }
    }

    private func choosePathFilterFolder() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.prompt = L10n.tr("Use This Folder")
        guard panel.runModal() == .OK, let path = panel.url?.standardizedFileURL.path else { return }
        pathFilter = path
        settings.recordRecentPathFilter(path)
    }
}

private struct ColumnResizeHandle: ViewModifier {
    @Binding var width: CGFloat
    let range: ClosedRange<CGFloat>
    @State private var dragStartWidth: CGFloat?
    @State private var isCursorPushed = false

    func body(content: Content) -> some View {
        content.overlay(alignment: .trailing) {
            Rectangle()
                .fill(Color.clear)
                .frame(width: 8)
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(minimumDistance: 0)
                        .onChanged { value in
                            let start = dragStartWidth ?? width
                            dragStartWidth = start
                            width = min(max(start + value.translation.width, range.lowerBound), range.upperBound)
                        }
                        .onEnded { _ in
                            dragStartWidth = nil
                        }
                )
                .onHover { hovering in
                    if hovering, !isCursorPushed {
                        NSCursor.resizeLeftRight.push()
                        isCursorPushed = true
                    } else if !hovering, isCursorPushed {
                        NSCursor.pop()
                        isCursorPushed = false
                    }
                }
                .onDisappear {
                    if isCursorPushed {
                        NSCursor.pop()
                        isCursorPushed = false
                    }
                }
        }
    }
}

private extension View {
    func resizableColumn(width: Binding<CGFloat>, range: ClosedRange<CGFloat>) -> some View {
        modifier(ColumnResizeHandle(width: width, range: range))
    }
}
