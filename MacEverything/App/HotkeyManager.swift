import Cocoa
import Carbon.HIToolbox

@MainActor
class HotkeyManager {
    private var hotKeyRef: EventHotKeyRef?
    private var eventHandlerRef: EventHandlerRef?
    private var registeredKey: (code: UInt32, modifiers: UInt32)?
    private var registeredID: UInt32 = 0

    func register() {
        let defaults = UserDefaults.standard
        let hasSavedShortcut = defaults.object(forKey: "hotkeyKeyCode") != nil
        let keyCode = hasSavedShortcut ? UInt32(clamping: defaults.integer(forKey: "hotkeyKeyCode")) : UInt32(kVK_Space)
        let modifiers = hasSavedShortcut ? UInt32(clamping: defaults.integer(forKey: "hotkeyModifiers")) : UInt32(optionKey)
        _ = replaceShortcut(keyCode: keyCode, modifiers: modifiers)
    }

    func replaceShortcut(keyCode: UInt32, modifiers: UInt32) -> Bool {
        if let registeredKey, registeredKey.code == keyCode, registeredKey.modifiers == modifiers {
            return true
        }
        let newID: UInt32 = registeredID == 1 ? 2 : 1
        let hotKeyID = EventHotKeyID(signature: OSType(0x4D455648), id: newID)
        var ref: EventHotKeyRef?
        let status = RegisterEventHotKey(keyCode, modifiers, hotKeyID,
            GetApplicationEventTarget(), OptionBits(kEventHotKeyExclusive), &ref)
        guard status == noErr, let ref else {
            AppLogger.error("Hotkey", "Failed to register hotkey: status \(status)")
            return false
        }

        if let previous = hotKeyRef { UnregisterEventHotKey(previous) }
        hotKeyRef = ref
        registeredID = newID
        registeredKey = (keyCode, modifiers)

        // Only install event handler once
        if eventHandlerRef == nil {
            var eventSpec = EventTypeSpec(eventClass: OSType(kEventClassKeyboard),
                                          eventKind: UInt32(kEventHotKeyPressed))
            InstallEventHandler(GetApplicationEventTarget(), { _, event, _ -> OSStatus in
                let mainWindow = NSApp.orderedWindows.first { SearchWindowSupport.isSearchWindow($0) }
                if NSApp.isActive, let window = mainWindow, window.isVisible, !NSApp.isHidden {
                    NSApp.hide(nil)
                } else {
                    NSApp.activate(ignoringOtherApps: true)
                    if let window = mainWindow {
                        SearchWindowSupport.restore(window)
                    } else if let appDelegate = NSApp.delegate as? AppDelegate {
                        appDelegate.newSearchTab()
                    }
                }
                return noErr
            }, 1, &eventSpec, nil, &eventHandlerRef)
        }
        return true
    }

    deinit {
        if let ref = hotKeyRef {
            UnregisterEventHotKey(ref)
        }
        if let handler = eventHandlerRef {
            RemoveEventHandler(handler)
        }
    }
}
