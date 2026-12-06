import Foundation

enum SearchMode: String, CaseIterable, Codable, Identifiable {
    case filename
    case content

    var id: String { rawValue }
}

enum DefaultSearchMode: String, CaseIterable, Identifiable {
    case filename
    case content
    case lastUsed

    var id: String { rawValue }

    func resolved(lastUsed: SearchMode) -> SearchMode {
        switch self {
        case .filename: return .filename
        case .content: return .content
        case .lastUsed: return lastUsed
        }
    }
}

/// Explicit syntax takes priority over the window's mode. Keep the keyword
/// verbatim: whitespace and punctuation can be meaningful in content searches.
struct SearchInput {
    let mode: SearchMode
    let keyword: String
    let hasContentPrefix: Bool

    init(text: String, mode: SearchMode) {
        let lower = text.lowercased()
        let prefixLength = lower.hasPrefix("infile:") ? 7 : (lower.hasPrefix("content:") ? 8 : 0)
        hasContentPrefix = prefixLength > 0
        self.mode = hasContentPrefix ? .content : mode
        keyword = String(text.dropFirst(prefixLength))
    }
}


enum ContentQueryState {
    case idle, awaitingSubmit, searching, tooShort, updatingIndex, complete

    var isSearching: Bool { self == .searching }
    var canExport: Bool { self == .complete }
}

enum ContentSearchPolicy {
    static func isShort(_ keyword: String) -> Bool {
        keyword.decomposedStringWithCanonicalMapping
            .folding(options: .caseInsensitive, locale: nil)
            .precomposedStringWithCanonicalMapping.utf8.count < 3
    }

    static func supports(_ keyword: String, allowShort: Bool = true) -> Bool {
        !keyword.isEmpty && (allowShort || !isShort(keyword))
    }

    static func refreshKeyword(_ keyword: String, searchAsYouType: Bool, submittedKeyword: String?, allowShort: Bool = true) -> String? {
        guard supports(keyword, allowShort: allowShort),
              submittedKeyword == keyword || (searchAsYouType && !isShort(keyword)) else { return nil }
        return keyword
    }
}


enum SearchExportPolicy {
    static func canExport(totalMatches: Int, isContentSearch: Bool, state: ContentQueryState) -> Bool {
        totalMatches > 0 && (!isContentSearch || state.canExport)
    }
}
