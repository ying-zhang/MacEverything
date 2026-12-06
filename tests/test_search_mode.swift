import Foundation

@main
struct SearchModeTests {
    static func main() {
        let cases: [(String, SearchMode, SearchMode, String, Bool)] = [
            ("TODO", .filename, .filename, "TODO", false),
            ("TODO", .content, .content, "TODO", false),
            ("infile:TODO", .filename, .content, "TODO", true),
            ("CONTENT:中文", .filename, .content, "中文", true),
            ("InFiLe: a:b ", .content, .content, " a:b ", true),
            ("", .content, .content, "", false),
            ("infile:", .filename, .content, "", true),
            ("report-infile:TODO", .filename, .filename, "report-infile:TODO", false),
            ("regex:.*", .content, .content, "regex:.*", false)
        ]
        for (text, mode, expectedMode, keyword, prefix) in cases {
            let input = SearchInput(text: text, mode: mode)
            precondition(input.mode == expectedMode && input.keyword == keyword && input.hasContentPrefix == prefix,
                         "Incorrect query routing: \(text)")
        }
        for lastUsed in SearchMode.allCases {
            precondition(DefaultSearchMode.filename.resolved(lastUsed: lastUsed) == .filename)
            precondition(DefaultSearchMode.content.resolved(lastUsed: lastUsed) == .content)
            precondition(DefaultSearchMode.lastUsed.resolved(lastUsed: lastUsed) == lastUsed)
        }
        for state in [ContentQueryState.idle, .awaitingSubmit, .searching, .tooShort, .complete] {
            precondition(SearchExportPolicy.canExport(totalMatches: 1, isContentSearch: true, state: state) == (state == .complete))
            precondition(!SearchExportPolicy.canExport(totalMatches: 0, isContentSearch: true, state: state))
            precondition(SearchExportPolicy.canExport(totalMatches: 1, isContentSearch: false, state: state))
        }
        let chosenMode = SearchMode.filename
        for query in ["infile:TODO", "content:abc"] {
            precondition(SearchInput(text: query, mode: chosenMode).mode == .content)
            precondition(SearchInput(text: "TODO", mode: chosenMode).mode == .filename)
            precondition(DefaultSearchMode.lastUsed.resolved(lastUsed: chosenMode) == .filename)
        }
        precondition(ContentQueryState.searching.isSearching && !ContentQueryState.searching.canExport)
        precondition(!ContentQueryState.complete.isSearching && ContentQueryState.complete.canExport)
        for state in [ContentQueryState.idle, .awaitingSubmit, .tooShort] {
            precondition(!state.isSearching && !state.canExport)
        }
        for keyword in ["1", "12", "a", "AI", "é", "e\u{301}", "abc", "2025", "中", "あ", "éé", "😀"] {
            precondition(ContentSearchPolicy.supports(keyword))
        }
        for keyword in [""] {
            precondition(!ContentSearchPolicy.supports(keyword))
        }
        for keyword in ["1", "12", "a", "é", "e\u{301}", "ﬁ"] {
            precondition(!ContentSearchPolicy.supports(keyword, allowShort: false))
        }
        precondition(ContentSearchPolicy.supports("中文", allowShort: false))
        precondition(ContentSearchPolicy.refreshKeyword("12", searchAsYouType: true, submittedKeyword: nil, allowShort: false) == nil)
        precondition(ContentSearchPolicy.refreshKeyword("12", searchAsYouType: true, submittedKeyword: nil) == nil)
        precondition(ContentSearchPolicy.refreshKeyword("12", searchAsYouType: true, submittedKeyword: "12") == "12")
        precondition(ContentSearchPolicy.refreshKeyword("draft", searchAsYouType: false, submittedKeyword: nil) == nil)
        precondition(ContentSearchPolicy.refreshKeyword("draft", searchAsYouType: false, submittedKeyword: "previous") == nil)
        precondition(ContentSearchPolicy.refreshKeyword("submitted", searchAsYouType: false, submittedKeyword: "submitted") == "submitted")
        precondition(ContentSearchPolicy.refreshKeyword("draft", searchAsYouType: true, submittedKeyword: nil) == "draft")
        print("Search mode tests passed (query routing, prefix compatibility, empty input, defaults)")
    }
}
