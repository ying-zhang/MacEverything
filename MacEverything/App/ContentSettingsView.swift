import SwiftUI

/// File type editor embedded in the unified content search settings page.
struct ContentSettingsView: View {
    @State private var extensions: [String] = []
    @State private var initialExtensions: [String] = []
    @State private var newExtension = ""
    private let extensionlessToken = "__no_extension__"
    private let namedFiles: Set<String> = ["makefile", "dockerfile", "readme", "license"]
    private let bridge = MacSearchBridge.shared()

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(L10n.tr("File Extensions"))
                .font(.subheadline)
            Text(L10n.tr("Common plain-text types are selected by default. PDF and Office documents are not plain-text files."))
                .font(.caption)
                .foregroundColor(.secondary)
            HStack {
                Menu(L10n.tr("Add Common Types")) {
                    Button(L10n.tr("Text & Documents")) {
                        addTypes(["txt", "md", "markdown", "rst", "csv", "tsv", "log", "tex"])
                    }
                    Button(L10n.tr("Source Code")) {
                        addTypes(["swift", "c", "h", "cpp", "hpp", "m", "mm", "py", "js", "ts", "jsx", "tsx", "rs", "go", "java", "kt", "sh"])
                    }
                    Button(L10n.tr("Configuration & Web")) {
                        addTypes(["json", "jsonl", "yaml", "yml", "toml", "ini", "cfg", "conf", "xml", "html", "css", "sql"])
                    }
                }
                .fixedSize()
                Button(L10n.tr("Restore Recommended Types")) {
                    extensions = bridge.contentDefaultExtensions().sorted()
                }
                Button(L10n.tr("Clear All Types")) {
                    extensions = []
                }
                .disabled(extensions.isEmpty)
            }
            Toggle(L10n.tr("Index files without an extension"), isOn: Binding(
                get: { extensions.contains(extensionlessToken) },
                set: { enabled in
                    extensions.removeAll { $0 == extensionlessToken }
                    if enabled { extensions.append(extensionlessToken) }
                }
            ))
            Text(L10n.tr("Without this option, only named files such as Makefile, Dockerfile, README and LICENSE are included without an extension. Binary files are always skipped."))
                .font(.caption)
                .foregroundColor(.secondary)
            Text(L10n.tr("Types such as env and gitignore also include .env and .gitignore. Hidden files must be enabled in Index settings."))
                .font(.caption)
                .foregroundColor(.secondary)
            ScrollView {
                FlowLayout(spacing: 4) {
                    ForEach(extensions.filter { $0 != extensionlessToken }.sorted(), id: \.self) { ext in
                        HStack(spacing: 4) {
                            Text(namedFiles.contains(ext) ? ext : ".\(ext)")
                            Button {
                                extensions.removeAll { $0 == ext }
                            } label: {
                                Image(systemName: "xmark.circle.fill")
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel(L10n.tr("Remove extension %@", ext))
                        }
                        .font(.caption)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 4)
                        .background(Capsule().fill(Color.secondary.opacity(0.12)))
                    }
                }
            }
            .frame(height: 110)
            if extensions.isEmpty {
                Text(L10n.tr("No file types selected. Content indexing will stop after you apply this change."))
                    .font(.caption)
                    .foregroundColor(.orange)
            }
            HStack {
                TextField(L10n.tr("Add extension..."), text: $newExtension)
                    .textFieldStyle(.roundedBorder)
                    .onSubmit { addExtension() }
                Button(L10n.tr("Add")) { addExtension() }
                    .disabled(newExtension.trimmingCharacters(in: .whitespaces).isEmpty)
                Button(L10n.tr("Apply File Types")) {
                    bridge.setContentExtensions(extensions)
                    initialExtensions = extensions
                    NotificationCenter.default.post(name: .rebuildContentIndex, object: nil)
                }
                .disabled(Set(extensions) == Set(initialExtensions))
            }
        }
        .onAppear {
            extensions = bridge.contentGetExtensions().sorted()
            initialExtensions = extensions
        }
    }

    private func addTypes(_ types: [String]) {
        extensions = Array(Set(extensions).union(types)).sorted()
    }

    private func addExtension() {
        let ext = newExtension.trimmingCharacters(in: .whitespaces).lowercased()
            .replacingOccurrences(of: ".", with: "")
        guard !ext.isEmpty, !extensions.contains(ext) else { return }
        addTypes([ext])
        newExtension = ""
    }
}

struct FlowLayout: Layout {
    var spacing: CGFloat = 4

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let result = layout(in: proposal.width ?? 0, subviews: subviews)
        return result.size
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        let result = layout(in: bounds.width, subviews: subviews)
        for (index, point) in result.positions.enumerated() {
            subviews[index].place(at: CGPoint(x: bounds.minX + point.x, y: bounds.minY + point.y),
                                  proposal: .unspecified)
        }
    }

    private func layout(in width: CGFloat, subviews: Subviews) -> (size: CGSize, positions: [CGPoint]) {
        var positions: [CGPoint] = []
        var x: CGFloat = 0
        var y: CGFloat = 0
        var rowHeight: CGFloat = 0
        var maxWidth: CGFloat = 0

        for subview in subviews {
            let size = subview.sizeThatFits(.unspecified)
            if x + size.width > width && x > 0 {
                x = 0
                y += rowHeight + spacing
                rowHeight = 0
            }
            positions.append(CGPoint(x: x, y: y))
            rowHeight = max(rowHeight, size.height)
            x += size.width + spacing
            maxWidth = max(maxWidth, x)
        }

        return (CGSize(width: maxWidth, height: y + rowHeight), positions)
    }
}
