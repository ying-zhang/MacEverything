import Foundation

private var failures = 0

private func expect(_ condition: Bool, _ message: String) {
    if !condition {
        failures += 1
        print("FAIL: \(message)")
    }
}

@main
struct ContentRootPolicyTests {
    static func main() {
        let mainRoots = ["/main/a", "/main/b"]
        let customRoots = ["/custom/text"]

        expect(ContentRootPolicy.runtimeRoots(
            useMainIndexRoots: true, indexRoots: mainRoots, customRoots: customRoots
        ) == mainRoots, "enabled switch uses main index roots")
        expect(ContentRootPolicy.runtimeRoots(
            useMainIndexRoots: false, indexRoots: mainRoots, customRoots: customRoots
        ) == customRoots, "disabled switch uses custom content roots")
        expect(ContentRootPolicy.runtimeRoots(
            useMainIndexRoots: false, indexRoots: mainRoots, customRoots: []
        ).isEmpty, "empty custom roots remain empty")

        expect(ContentRootPolicy.monitoredRoots(indexRoots: mainRoots, contentRoots: customRoots,
            contentEnabled: true) == mainRoots + customRoots, "volume events include independent content roots")
        expect(ContentRootPolicy.monitoredRoots(indexRoots: mainRoots, contentRoots: customRoots,
            contentEnabled: false) == mainRoots, "disabled content roots do not require monitoring")
        expect(ContentRootPolicy.monitoredRoots(indexRoots: mainRoots, contentRoots: mainRoots,
            contentEnabled: true) == mainRoots, "inherited roots are not duplicated")

        expect(ContentFileSizePolicy.limitsMB == [0.5, 1, 5, 10, 20], "only the five requested size options are available")
        for size in ContentFileSizePolicy.limitsMB {
            expect(ContentFileSizePolicy.normalized(size) == size, "supported limit survives restart")
        }
        expect(ContentFileSizePolicy.normalized(100) == 20, "legacy oversized limit clamps to 20 MB")
        expect(ContentFileSizePolicy.normalized(0.1) == 0.5, "legacy tiny limit migrates to 512 KB")
        expect(ContentFileSizePolicy.normalized(1.5) == 5, "legacy slider limit rounds to a supported option")
        expect(ContentFileSizePolicy.normalized(.nan) == 1, "invalid stored limit falls back to 1 MB")

        if failures > 0 { exit(1) }
        print("content root policy tests passed")
    }
}
