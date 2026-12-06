import XCTest

final class MacEverythingUITests: XCTestCase {
    var app: XCUIApplication!
    private var fixture: URL!
    private let fileName = "fixture-item.txt"
    private let contentKeyword = "content-regression-marker"

    override func setUpWithError() throws {
        continueAfterFailure = false
        fixture = FileManager.default.temporaryDirectory
            .appendingPathComponent("MacEverythingUITests-\(UUID().uuidString)")
        let files = fixture.appendingPathComponent("files")
        try FileManager.default.createDirectory(at: files, withIntermediateDirectories: true)
        try (contentKeyword + " 12").write(to: files.appendingPathComponent(fileName), atomically: true, encoding: .utf8)
    }

    private func launch(manualSearch: Bool = false) {
        app = XCUIApplication()
        app.launchArguments = ["-settings.language", "english"]
        app.launchEnvironment["MACEVERYTHING_UI_TEST_DIRECTORY"] = fixture.path
        app.launchEnvironment["MACEVERYTHING_UI_TEST_MANUAL_SEARCH"] = manualSearch ? "1" : "0"
        app.launch()
        if !app.textViews["searchField"].waitForExistence(timeout: 2) {
            app.typeKey("n", modifierFlags: [.command, .shift])
        }
        XCTAssertTrue(app.staticTexts["indexedCount"].waitForExistence(timeout: 15), app.debugDescription)
    }

    override func tearDownWithError() throws {
        app?.terminate()
        UserDefaults.standard.removePersistentDomain(forName: fixture.lastPathComponent)
        try FileManager.default.removeItem(at: fixture)
    }

    func testAppLaunchesSuccessfully() throws {
        launch()
        let window = app.windows.firstMatch
        XCTAssertTrue(window.exists, "Main window should exist")

        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5), "Search field should exist")
    }

    func testSearchProducesResults() throws {
        launch()
        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5))

        searchField.click()
        searchField.typeText("fixture")

        // Wait for results to appear
        let resultRow = app.groups["resultRow"].firstMatch
        XCTAssertTrue(resultRow.waitForExistence(timeout: 10), "At least one result should appear")
    }

    func testClearSearchField() throws {
        launch()
        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5))

        searchField.click()
        searchField.typeText("test")

        // Wait a moment for results
        Thread.sleep(forTimeInterval: 1)

        let clearButton = app.buttons["clearButton"]
        XCTAssertTrue(clearButton.waitForExistence(timeout: 5), "Clear button should appear")
        clearButton.click()

        // Verify field is cleared
        let fieldValue = searchField.value as? String ?? ""
        XCTAssertTrue(fieldValue.isEmpty, "Search field should be empty after clearing")
    }

    func testContentSearch() throws {
        launch()
        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5))

        searchField.click()
        searchField.typeText("infile:\(contentKeyword)")

        XCTAssertTrue(app.scrollViews["contentResultsList"].waitForExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts[fileName].waitForExistence(timeout: 15))
    }

    func testShortContentSearch() {
        launch()
        let searchField = app.textViews["searchField"]
        searchField.click()
        searchField.typeText("infile:12")
        XCTAssertTrue(app.staticTexts["Press Return to search file contents"].waitForExistence(timeout: 5))
        searchField.typeKey(.return, modifierFlags: [])
        XCTAssertTrue(app.scrollViews["contentResultsList"].waitForExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts[fileName].waitForExistence(timeout: 15))
    }

    func testShortContentSearchClearsPreviousCount() {
        launch()
        let searchField = app.textViews["searchField"]
        searchField.click()
        searchField.typeText("infile:\(contentKeyword)")
        let matchCount = app.staticTexts["matchCount"]
        XCTAssertTrue(matchCount.waitForExistence(timeout: 15))

        searchField.typeKey("a", modifierFlags: [.command])
        searchField.typeText("infile:12")
        XCTAssertTrue(app.staticTexts["Press Return to search file contents"].waitForExistence(timeout: 5))
        XCTAssertFalse(matchCount.exists)
        searchField.typeKey(.return, modifierFlags: [])
        XCTAssertTrue(matchCount.waitForExistence(timeout: 15))
    }

    func testShortContentModeDoesNotAcceptFilenameCompletion() {
        launch()
        let searchField = app.textViews["searchField"]
        searchField.click()
        searchField.typeText("ex")
        searchField.typeKey(.tab, modifierFlags: [])
        let completion = searchField.value as? String ?? ""
        XCTAssertTrue(completion.hasPrefix("ex") && completion.count > 2)

        searchField.typeKey("a", modifierFlags: [.command])
        searchField.typeText("ex")
        app.buttons["searchModeButton"].click()
        XCTAssertTrue(app.staticTexts["Press Return to search file contents"].waitForExistence(timeout: 5))
        searchField.click()
        searchField.typeKey(.tab, modifierFlags: [])
        XCTAssertEqual(searchField.value as? String, "ex")
    }

    func testManualContentSearchWaitsForReturn() throws {
        let filenameOnly = "\(contentKeyword)-filename-only.txt"
        try "unrelated body".write(to: fixture.appendingPathComponent("files/\(filenameOnly)"),
                                   atomically: true, encoding: .utf8)
        launch(manualSearch: true)
        let searchField = app.textViews["searchField"]
        searchField.click()
        searchField.typeText("infile:\(contentKeyword)")
        XCTAssertTrue(app.staticTexts["Press Return to search file contents"].exists)
        XCTAssertFalse(app.scrollViews["contentResultsList"].exists)

        let includeFilenames = app.checkBoxes["contentSearchIncludesFilenamesToggle"]
        XCTAssertTrue(includeFilenames.waitForExistence(timeout: 5))
        includeFilenames.click()
        XCTAssertTrue(app.staticTexts["Press Return to search file contents"].exists)
        XCTAssertFalse(app.scrollViews["contentResultsList"].exists)
        includeFilenames.click()

        searchField.click()
        searchField.typeKey(.return, modifierFlags: [])
        XCTAssertTrue(app.scrollViews["contentResultsList"].waitForExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts[fileName].waitForExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts[filenameOnly].waitForExistence(timeout: 15))

        includeFilenames.click()
        XCTAssertTrue(app.staticTexts[filenameOnly].waitForNonExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts[fileName].exists)
    }

    func testRapidTyping() throws {
        launch()
        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5))

        searchField.click()

        // Type rapidly - should not crash
        for char in "abcdefghij" {
            searchField.typeText(String(char))
        }

        Thread.sleep(forTimeInterval: 2)

        // App should still be responsive
        XCTAssertTrue(searchField.exists, "App should still be responsive after rapid typing")
    }

    func testResultCountDisplayed() throws {
        launch()
        let searchField = app.textViews["searchField"]
        XCTAssertTrue(searchField.waitForExistence(timeout: 5))

        searchField.click()
        searchField.typeText("fixture")

        let matchCount = app.staticTexts["matchCount"]
        XCTAssertTrue(matchCount.waitForExistence(timeout: 10), "Match count should be displayed")
    }

    func testStatusBarShowsIndexedCount() throws {
        launch()
        let indexedCount = app.staticTexts["indexedCount"]
        XCTAssertTrue(indexedCount.waitForExistence(timeout: 30), "Indexed count should appear after scan")

        XCTAssertTrue(indexedCount.label.contains("1 indexed items"))
    }
}
