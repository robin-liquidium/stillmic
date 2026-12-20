import AppKit
import Foundation
import XCTest
@testable import Stillmic

/// Fast, non-blocking headless AppKit menu and status-icon tests (zero CoreAudio I/O,
/// zero focus stealing, never touches a running Stillmic install or coreaudiod).
@MainActor
final class MenuUITests: XCTestCase {
    private func isolatedDefaults() -> (UserDefaults, String) {
        let suite = "build.robin.stillmic.tests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        return (defaults, suite)
    }

    func testWaveformIconsRenderDistinctTemplateBitmaps() throws {
        _ = NSApplication.shared
        let enabledIcon = makeWaveformIcon(slashed: false)
        let disabledIcon = makeWaveformIcon(slashed: true)

        XCTAssertTrue(enabledIcon.isTemplate)
        XCTAssertTrue(disabledIcon.isTemplate)
        XCTAssertEqual(enabledIcon.size, NSSize(width: 18, height: 18))
        XCTAssertEqual(disabledIcon.size, NSSize(width: 18, height: 18))

        let enabledData = try XCTUnwrap(enabledIcon.tiffRepresentation)
        let disabledData = try XCTUnwrap(disabledIcon.tiffRepresentation)
        XCTAssertGreaterThan(enabledData.count, 100)
        XCTAssertNotEqual(enabledData, disabledData, "Slashed disabled icon must differ from enabled waveform icon")

        if let rawDir = ProcessInfo.processInfo.environment["HEADLESS_SNAPSHOT_DIR"], !rawDir.isEmpty {
            let dirURL = URL(fileURLWithPath: rawDir, isDirectory: true)
            try FileManager.default.createDirectory(at: dirURL, withIntermediateDirectories: true)
            for (name, img) in [("stillmic-icon-enabled", enabledIcon), ("stillmic-icon-disabled", disabledIcon)] {
                if let tiff = img.tiffRepresentation,
                   let rep = NSBitmapImageRep(data: tiff),
                   let png = rep.representation(using: .png, properties: [:]) {
                    try png.write(to: dirURL.appendingPathComponent("\(name).png"), options: .atomic)
                }
            }
        }
    }

    func testMenuReflectsDriverPermissionActiveStereoMicAndTeardown() throws {
        _ = NSApplication.shared
        let (defaults, suite) = isolatedDefaults()
        defer { defaults.removePersistentDomain(forName: suite) }

        let controller = Controller(pipeline: nil, defaults: defaults)
        let menu = NSMenu()
        let stereoMic = Mic(id: 101, uid: "usb-stereo", name: "Studio USB", priority: 1, channels: 2)
        let builtInMic = Mic(id: 102, uid: "builtin", name: "MacBook Pro Microphone", priority: 0, channels: 1)

        // 1. Driver not installed offers Install action.
        controller.configureStateForTesting(visibleInstalled: false)
        controller.populateMenu(
            menu,
            permission: .granted,
            availableMics: [builtInMic],
            selectedMic: builtInMic,
            installedDriverVersion: nil,
            bundledDriverVersion: 4
        )
        XCTAssertEqual(menu.items.first?.title, "Stillmic Mic is not installed")
        XCTAssertTrue(menu.items.contains { $0.title == "Install Stillmic Mic…" })
        XCTAssertFalse(menu.items.contains { $0.title == "Uninstall Stillmic Mic…" })

        // 2. Denied permission offers Open Microphone Settings and Update driver when outdated.
        controller.configureStateForTesting(visibleInstalled: true)
        controller.populateMenu(
            menu,
            permission: .denied,
            availableMics: [builtInMic],
            selectedMic: builtInMic,
            installedDriverVersion: 3,
            bundledDriverVersion: 4
        )
        XCTAssertEqual(menu.items.first?.title, "Microphone access denied")
        XCTAssertTrue(menu.items.contains { $0.title == "Open Microphone Settings…" })
        XCTAssertTrue(menu.items.contains { $0.title == "Update Stillmic Mic…" })
        XCTAssertTrue(menu.items.contains { $0.title == "Uninstall Stillmic Mic…" })

        // 3. Active stereo mic shows Cleaning status, Microphone submenu, and Input Channel submenu.
        controller.configureStateForTesting(visibleInstalled: true, activeMic: stereoMic)
        controller.populateMenu(
            menu,
            permission: .granted,
            availableMics: [builtInMic, stereoMic],
            selectedMic: stereoMic,
            installedDriverVersion: 4,
            bundledDriverVersion: 4
        )
        XCTAssertEqual(menu.items.first?.title, "Cleaning Studio USB")

        let toggleItem = try XCTUnwrap(menu.items.first { $0.title == "Noise Removal" })
        XCTAssertEqual(toggleItem.state, .on)

        let channelMenuItem = try XCTUnwrap(menu.items.first { $0.title == "Input Channel" })
        let channelSubmenu = try XCTUnwrap(channelMenuItem.submenu)
        XCTAssertEqual(channelSubmenu.items.map(\.title), ["Mix (1 + 2)", "Channel 1", "Channel 2"])
        XCTAssertEqual(channelSubmenu.items[0].state, .on)

        // Selecting Channel 2 persists channel choice and toggling Noise Removal switches to Passing through.
        let channel2Item = channelSubmenu.items[2]
        XCTAssertTrue(NSApp.sendAction(try XCTUnwrap(channel2Item.action), to: channel2Item.target, from: channel2Item))
        XCTAssertTrue(NSApp.sendAction(try XCTUnwrap(toggleItem.action), to: toggleItem.target, from: toggleItem))

        controller.populateMenu(
            menu,
            permission: .granted,
            availableMics: [builtInMic, stereoMic],
            selectedMic: stereoMic,
            installedDriverVersion: 4,
            bundledDriverVersion: 4
        )
        XCTAssertEqual(menu.items.first?.title, "Passing through Studio USB")
        XCTAssertEqual(menu.items.first { $0.title == "Noise Removal" }?.state, .off)
        let updatedChannels = try XCTUnwrap(menu.items.first { $0.title == "Input Channel" }?.submenu)
        XCTAssertEqual(updatedChannels.items[2].state, .on)

        // 4. Idle states (with and without an available mic) never touch live CoreAudio.
        controller.configureStateForTesting(visibleInstalled: true, activeMic: nil, failed: false)
        controller.populateMenu(
            menu,
            permission: .granted,
            availableMics: [builtInMic],
            selectedMic: builtInMic,
            installedDriverVersion: 4,
            bundledDriverVersion: 4,
            visibleRunning: false
        )
        XCTAssertEqual(menu.items.first?.title, "Idle: no app is using Stillmic")

        controller.populateMenu(
            menu,
            permission: .granted,
            availableMics: [],
            selectedMic: nil,
            installedDriverVersion: 4,
            bundledDriverVersion: 4,
            visibleRunning: true
        )
        XCTAssertEqual(menu.items.first?.title, "No microphone available")

        // 5. Closing the menu tears down items on the next main turn to keep idle RAM flat.
        controller.menuWillOpen(menu)
        controller.menuDidClose(menu)
        let exp = expectation(description: "menu torn down after close")
        DispatchQueue.main.async { exp.fulfill() }
        wait(for: [exp], timeout: 1.0)
        XCTAssertTrue(menu.items.isEmpty)
    }
}
