enum ContentRootPolicy {
    static func monitoredRoots(indexRoots: [String], contentRoots: [String], contentEnabled: Bool) -> [String] {
        var roots = indexRoots
        if contentEnabled {
            for root in contentRoots where !roots.contains(root) { roots.append(root) }
        }
        return roots
    }

    static func runtimeRoots(useMainIndexRoots: Bool,
                             indexRoots: [String],
                             customRoots: [String]) -> [String] {
        useMainIndexRoots ? indexRoots : customRoots
    }
}

/// Shared settings policy so old slider values migrate to supported presets.
enum ContentFileSizePolicy {
    static let limitsMB: [Double] = [0.5, 1, 5, 10, 20]

    static func normalized(_ size: Double) -> Double {
        guard size.isFinite else { return 1 }
        return limitsMB.first { $0 >= size } ?? 20
    }
}
