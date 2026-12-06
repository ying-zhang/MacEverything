import SwiftUI
import Carbon.HIToolbox

struct ShortcutSettingsView: View {
    @ObservedObject private var settings = AppSettings.shared
    private enum RecordingTarget { case global, searchMode }
    @State private var recordingTarget: RecordingTarget?
    @State private var currentShortcut = ""
    @State private var modifiers = UInt32(optionKey)
    @State private var keyCode = UInt32(kVK_Space)
    @State private var shortcutError = ""

    var body: some View {
        VStack(alignment: .leading, spacing: 20) {
            Text(L10n.tr("Shortcut Settings"))
                .font(.title2.weight(.semibold))

            shortcutRow(title: L10n.tr("Show or Hide MacEverything"),
                        value: currentShortcut, target: .global) {
                guard settings.searchModeShortcutKeyCode != UInt32(kVK_Space) ||
                      settings.searchModeShortcutModifiers != UInt32(optionKey) else {
                    shortcutError = L10n.tr("This shortcut is already in use. Choose another combination.")
                    return
                }
                _ = saveGlobalShortcut(keyCode: UInt32(kVK_Space), modifiers: UInt32(optionKey))
            }
            Divider()
            shortcutRow(title: L10n.tr("Switch Search Mode"),
                        value: describeShortcut(keyCode: settings.searchModeShortcutKeyCode,
                                                modifiers: settings.searchModeShortcutModifiers),
                        target: .searchMode) {
                guard keyCode != UInt32(kVK_ANSI_F) || modifiers != UInt32(cmdKey | optionKey) else {
                    shortcutError = L10n.tr("This shortcut is already in use. Choose another combination.")
                    return
                }
                settings.searchModeShortcutKeyCode = UInt32(kVK_ANSI_F)
                settings.searchModeShortcutModifiers = UInt32(cmdKey | optionKey)
                settings.searchModeShortcutCharacter = "f"
            }
            Text(L10n.tr("Switches filename and content search in the active search window."))
                .font(.caption)
                .foregroundColor(.secondary)

            if !shortcutError.isEmpty {
                Text(shortcutError).font(.caption).foregroundColor(.red)
            } else if keyCode == settings.searchModeShortcutKeyCode &&
                        modifiers == settings.searchModeShortcutModifiers {
                Text(L10n.tr("The global shortcut takes priority. Choose a different shortcut to switch search modes."))
                    .font(.caption).foregroundColor(.secondary)
            }
            if let target = recordingTarget {
                ShortcutRecorderView(
                    onKeyCombo: { newKeyCode, newModifiers, character in
                        let conflictsWithOtherShortcut = target == .searchMode
                            ? newKeyCode == keyCode && newModifiers == modifiers
                            : newKeyCode == settings.searchModeShortcutKeyCode && newModifiers == settings.searchModeShortcutModifiers
                        let unchanged = target == .searchMode &&
                            newKeyCode == settings.searchModeShortcutKeyCode &&
                            newModifiers == settings.searchModeShortcutModifiers &&
                            character == settings.searchModeShortcutCharacter
                        if conflictsWithOtherShortcut || (!unchanged && menuUses(character: character, modifiers: newModifiers)) {
                            shortcutError = L10n.tr("This shortcut is already in use. Choose another combination.")
                            return
                        }
                        if target == .global {
                            guard saveGlobalShortcut(keyCode: newKeyCode, modifiers: newModifiers) else { return }
                        } else {
                            settings.searchModeShortcutKeyCode = newKeyCode
                            settings.searchModeShortcutModifiers = newModifiers
                            settings.searchModeShortcutCharacter = character
                        }
                        recordingTarget = nil
                        shortcutError = ""
                    },
                    onCancel: { recordingTarget = nil; shortcutError = "" }
                )
                .frame(width: 0, height: 0)
                .id(target)
            }
            HStack {
                Spacer()
                Button(L10n.tr("Close")) { NSApp.keyWindow?.close() }
                    .keyboardShortcut(.cancelAction)
            }
        }
        .padding(24)
        .frame(width: 440)
        .onAppear { loadSaved() }
    }

    private func shortcutRow(title: String, value: String, target: RecordingTarget,
                             reset: @escaping () -> Void) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(title).font(.headline)
            HStack {
                Button {
                    shortcutError = ""
                    recordingTarget = recordingTarget == target ? nil : target
                } label: {
                    Text(recordingTarget == target ? L10n.tr("Press a key combination...") : value)
                        .font(.system(.body, design: .monospaced))
                        .foregroundColor(recordingTarget == target ? .accentColor : .primary)
                        .frame(maxWidth: .infinity, minHeight: 36)
                        .background(Color(nsColor: .controlBackgroundColor), in: RoundedRectangle(cornerRadius: 8))
                        .overlay(RoundedRectangle(cornerRadius: 8)
                            .strokeBorder(recordingTarget == target ? Color.accentColor : Color.secondary.opacity(0.35)))
                }
                .buttonStyle(.plain)
                Button(L10n.tr("Reset to Default")) {
                    recordingTarget = nil
                    shortcutError = ""
                    reset()
                }
            }
        }
    }

    private func menuUses(character: String, modifiers: UInt32) -> Bool {
        var flags: NSEvent.ModifierFlags = []
        if modifiers & UInt32(cmdKey) != 0 { flags.insert(.command) }
        if modifiers & UInt32(optionKey) != 0 { flags.insert(.option) }
        if modifiers & UInt32(controlKey) != 0 { flags.insert(.control) }
        if modifiers & UInt32(shiftKey) != 0 { flags.insert(.shift) }
        func containsShortcut(_ menu: NSMenu) -> Bool {
            menu.items.contains { item in
                if let submenu = item.submenu, containsShortcut(submenu) { return true }
                return !item.keyEquivalent.isEmpty && item.keyEquivalent.lowercased() == character &&
                    item.keyEquivalentModifierMask.intersection([.command, .option, .control, .shift]) == flags
            }
        }
        return NSApp.mainMenu.map(containsShortcut) ?? false
    }

    private func loadSaved() {
        let defaults = UserDefaults.standard
        if defaults.object(forKey: "hotkeyKeyCode") != nil {
            keyCode = UInt32(clamping: defaults.integer(forKey: "hotkeyKeyCode"))
            modifiers = UInt32(clamping: defaults.integer(forKey: "hotkeyModifiers"))
        }
        currentShortcut = describeShortcut(keyCode: keyCode, modifiers: modifiers)
    }

    private func saveGlobalShortcut(keyCode: UInt32, modifiers: UInt32) -> Bool {
        guard let delegate = NSApp.delegate as? AppDelegate,
              delegate.replaceGlobalShortcut(keyCode: keyCode, modifiers: modifiers) else {
            shortcutError = L10n.tr("macOS could not register this global shortcut. Choose another combination.")
            return false
        }
        self.keyCode = keyCode
        self.modifiers = modifiers
        currentShortcut = describeShortcut(keyCode: keyCode, modifiers: modifiers)
        UserDefaults.standard.set(Int(keyCode), forKey: "hotkeyKeyCode")
        UserDefaults.standard.set(Int(modifiers), forKey: "hotkeyModifiers")
        return true
    }
}

func describeShortcut(keyCode: UInt32, modifiers: UInt32) -> String {
    var parts: [String] = []

    if modifiers & UInt32(controlKey) != 0 { parts.append("⌃") }
    if modifiers & UInt32(optionKey) != 0 { parts.append("⌥") }
    if modifiers & UInt32(shiftKey) != 0 { parts.append("⇧") }
    if modifiers & UInt32(cmdKey) != 0 { parts.append("⌘") }

    let keyName: String
    switch Int(keyCode) {
    case kVK_Space: keyName = L10n.tr("Space")
    case kVK_Return: keyName = L10n.tr("Return")
    case kVK_Tab: keyName = "Tab"
    case kVK_Escape: keyName = "Esc"
    case kVK_Delete: keyName = L10n.tr("Delete")
    case kVK_ForwardDelete: keyName = L10n.tr("Fwd Delete")
    case kVK_UpArrow: keyName = "↑"
    case kVK_DownArrow: keyName = "↓"
    case kVK_LeftArrow: keyName = "←"
    case kVK_RightArrow: keyName = "→"
    case kVK_ANSI_A: keyName = "A"
    case kVK_ANSI_B: keyName = "B"
    case kVK_ANSI_C: keyName = "C"
    case kVK_ANSI_D: keyName = "D"
    case kVK_ANSI_E: keyName = "E"
    case kVK_ANSI_F: keyName = "F"
    case kVK_ANSI_G: keyName = "G"
    case kVK_ANSI_H: keyName = "H"
    case kVK_ANSI_I: keyName = "I"
    case kVK_ANSI_J: keyName = "J"
    case kVK_ANSI_K: keyName = "K"
    case kVK_ANSI_L: keyName = "L"
    case kVK_ANSI_M: keyName = "M"
    case kVK_ANSI_N: keyName = "N"
    case kVK_ANSI_O: keyName = "O"
    case kVK_ANSI_P: keyName = "P"
    case kVK_ANSI_Q: keyName = "Q"
    case kVK_ANSI_R: keyName = "R"
    case kVK_ANSI_S: keyName = "S"
    case kVK_ANSI_T: keyName = "T"
    case kVK_ANSI_U: keyName = "U"
    case kVK_ANSI_V: keyName = "V"
    case kVK_ANSI_W: keyName = "W"
    case kVK_ANSI_X: keyName = "X"
    case kVK_ANSI_Y: keyName = "Y"
    case kVK_ANSI_Z: keyName = "Z"
    case kVK_ANSI_0: keyName = "0"
    case kVK_ANSI_1: keyName = "1"
    case kVK_ANSI_2: keyName = "2"
    case kVK_ANSI_3: keyName = "3"
    case kVK_ANSI_4: keyName = "4"
    case kVK_ANSI_5: keyName = "5"
    case kVK_ANSI_6: keyName = "6"
    case kVK_ANSI_7: keyName = "7"
    case kVK_ANSI_8: keyName = "8"
    case kVK_ANSI_9: keyName = "9"
    case kVK_F1: keyName = "F1"
    case kVK_F2: keyName = "F2"
    case kVK_F3: keyName = "F3"
    case kVK_F4: keyName = "F4"
    case kVK_F5: keyName = "F5"
    case kVK_F6: keyName = "F6"
    case kVK_F7: keyName = "F7"
    case kVK_F8: keyName = "F8"
    case kVK_F9: keyName = "F9"
    case kVK_F10: keyName = "F10"
    case kVK_F11: keyName = "F11"
    case kVK_F12: keyName = "F12"
    default: keyName = "Key(\(keyCode))"
    }

    parts.append(keyName)
    return parts.joined(separator: "")
}

// NSView-based key recorder to capture raw key events
struct ShortcutRecorderView: NSViewRepresentable {
    var onKeyCombo: (UInt32, UInt32, String) -> Void
    var onCancel: () -> Void

    func makeNSView(context: Context) -> ShortcutRecorderNSView {
        let view = ShortcutRecorderNSView()
        view.onKeyCombo = onKeyCombo
        view.onCancel = onCancel
        DispatchQueue.main.async {
            view.window?.makeFirstResponder(view)
        }
        return view
    }

    func updateNSView(_ nsView: ShortcutRecorderNSView, context: Context) {
        nsView.onKeyCombo = onKeyCombo
        nsView.onCancel = onCancel
    }
}

class ShortcutRecorderNSView: NSView {
    var onKeyCombo: ((UInt32, UInt32, String) -> Void)?
    var onCancel: (() -> Void)?

    override var acceptsFirstResponder: Bool { true }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        guard window?.firstResponder === self else { return false }
        keyDown(with: event)
        return true
    }

    override func keyDown(with event: NSEvent) {
        let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)

        // Escape without modifiers cancels
        if event.keyCode == UInt16(kVK_Escape) && flags.isEmpty {
            onCancel?()
            return
        }

        // Require at least one modifier
        var carbonModifiers: UInt32 = 0
        if flags.contains(.command) { carbonModifiers |= UInt32(cmdKey) }
        if flags.contains(.option) { carbonModifiers |= UInt32(optionKey) }
        if flags.contains(.control) { carbonModifiers |= UInt32(controlKey) }
        if flags.contains(.shift) { carbonModifiers |= UInt32(shiftKey) }

        if carbonModifiers == 0 {
            NSSound.beep()
            return
        }

        if Self.isReservedShortcut(keyCode: UInt32(event.keyCode), modifiers: carbonModifiers) {
            NSSound.beep()
            return
        }

        guard let character = event.characters(byApplyingModifiers: [])?.lowercased(), character.count == 1 else {
            NSSound.beep()
            return
        }
        onKeyCombo?(UInt32(event.keyCode), carbonModifiers, character)
    }

    override func flagsChanged(with event: NSEvent) {
        // Ignore pure modifier key presses
    }

    private static func isReservedShortcut(keyCode: UInt32, modifiers: UInt32) -> Bool {
        let cmdOnly = UInt32(cmdKey)
        let cmdShift = UInt32(cmdKey) | UInt32(shiftKey)
        let reserved: [(UInt32, UInt32)] = [
            (UInt32(kVK_ANSI_Q), cmdOnly),     // Cmd+Q
            (UInt32(kVK_ANSI_W), cmdOnly),     // Cmd+W
            (UInt32(kVK_Tab), cmdOnly),         // Cmd+Tab
            (UInt32(kVK_Space), cmdOnly),       // Cmd+Space (Spotlight)
            (UInt32(kVK_ANSI_H), cmdOnly),     // Cmd+H
            (UInt32(kVK_ANSI_M), cmdOnly),     // Cmd+M
            (UInt32(kVK_ANSI_Q), cmdShift),    // Cmd+Shift+Q (logout)
            (UInt32(kVK_ANSI_A), cmdOnly),     // Cmd+A
            (UInt32(kVK_ANSI_C), cmdOnly),     // Cmd+C
            (UInt32(kVK_ANSI_F), cmdOnly),     // Cmd+F
            (UInt32(kVK_ANSI_N), cmdOnly),     // Cmd+N
            (UInt32(kVK_ANSI_S), cmdOnly),     // Cmd+S
            (UInt32(kVK_ANSI_V), cmdOnly),     // Cmd+V
            (UInt32(kVK_ANSI_X), cmdOnly),     // Cmd+X
            (UInt32(kVK_ANSI_Z), cmdOnly),     // Cmd+Z
        ]
        return reserved.contains { $0.0 == keyCode && $0.1 == modifiers }
    }
}
