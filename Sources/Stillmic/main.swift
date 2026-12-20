import AppKit
import CDFN
import CoreAudio
import Darwin
import ObjectiveC
import ServiceManagement

private let visibleUID = "Stillmic:visible:48k2ch"
private let engineUID = "Stillmic:engine:48k2ch"
private let installedDriver = "/Library/Audio/Plug-Ins/HAL/Stillmic.driver"
private let releaseTeamID = "5S5288W3R7"

// Run out-of-process updater worker / atomic applier before touching AppKit or CoreAudio.
if let helperExitCode = UpdateService.runHelperIfRequested(arguments: CommandLine.arguments) {
    exit(helperExitCode)
}

// `--no-audio` shows the menu without touching audio devices or login items, for UI and memory checks.
private let noAudio = CommandLine.arguments.contains("--no-audio")

// MARK: - Core Audio helpers

private func address(_ selector: AudioObjectPropertySelector,
                     _ scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal) -> AudioObjectPropertyAddress {
    AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: kAudioObjectPropertyElementMain)
}

private func stringProperty(_ id: AudioObjectID, _ selector: AudioObjectPropertySelector) -> String? {
    var a = address(selector)
    var value: Unmanaged<CFString>?
    var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
    guard AudioObjectGetPropertyData(id, &a, 0, nil, &size, &value) == noErr, let value else { return nil }
    return value.takeRetainedValue() as String
}

private func isAlive(_ id: AudioObjectID) -> Bool {
    guard id != 0 else { return false }
    var a = address(kAudioDevicePropertyDeviceIsAlive)
    var value: UInt32 = 0
    var n = UInt32(MemoryLayout<UInt32>.size)
    return AudioObjectGetPropertyData(id, &a, 0, nil, &n, &value) == noErr && value != 0
}

private func device(uid: String) -> AudioObjectID {
    var a = address(kAudioHardwarePropertyTranslateUIDToDevice)
    var cfUID = uid as CFString
    var id = AudioObjectID(0)
    var size = UInt32(MemoryLayout<AudioObjectID>.size)
    let st = withUnsafePointer(to: &cfUID) {
        AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a,
                                   UInt32(MemoryLayout<CFString>.size), $0, &size, &id)
    }
    return st == noErr ? id : 0
}

struct Mic {
    let id: AudioObjectID
    let uid: String
    let name: String
    let priority: Int
    let channels: Int
}

private func inputChannelCount(_ id: AudioObjectID) -> Int {
    var a = address(kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput)
    var size: UInt32 = 0
    guard AudioObjectGetPropertyDataSize(id, &a, 0, nil, &size) == noErr, size > 0 else { return 0 }
    let raw = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: MemoryLayout<AudioBufferList>.alignment)
    defer { raw.deallocate() }
    guard AudioObjectGetPropertyData(id, &a, 0, nil, &size, raw) == noErr else { return 0 }
    let list = UnsafeMutableAudioBufferListPointer(raw.assumingMemoryBound(to: AudioBufferList.self))
    return list.reduce(0) { $0 + Int($1.mNumberChannels) }
}

private func transportPriority(_ transport: UInt32) -> Int {
    switch transport {
    case kAudioDeviceTransportTypeBuiltIn:
        return 0
    case kAudioDeviceTransportTypeUSB,
         kAudioDeviceTransportTypeThunderbolt,
         kAudioDeviceTransportTypePCI,
         kAudioDeviceTransportTypeFireWire,
         kAudioDeviceTransportTypeAVB,
         kAudioDeviceTransportTypeDisplayPort,
         kAudioDeviceTransportTypeHDMI:
        return 1
    case kAudioDeviceTransportTypeBluetooth,
         kAudioDeviceTransportTypeBluetoothLE:
        return 2
    default:
        return 3
    }
}

private func inputDevices() -> [Mic] {
    let system = AudioObjectID(kAudioObjectSystemObject)
    var a = address(kAudioHardwarePropertyDevices)
    var size: UInt32 = 0
    guard AudioObjectGetPropertyDataSize(system, &a, 0, nil, &size) == noErr else { return [] }
    var ids = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.size)
    guard AudioObjectGetPropertyData(system, &a, 0, nil, &size, &ids) == noErr else { return [] }

    return ids.compactMap { id in
        var streams = address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput)
        var streamBytes: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(id, &streams, 0, nil, &streamBytes) == noErr, streamBytes > 0,
              let uid = stringProperty(id, kAudioDevicePropertyDeviceUID), uid != visibleUID,
              let name = stringProperty(id, kAudioObjectPropertyName) else { return nil }
        var t = address(kAudioDevicePropertyTransportType)
        var transport: UInt32 = 0
        var n = UInt32(MemoryLayout<UInt32>.size)
        AudioObjectGetPropertyData(id, &t, 0, nil, &n, &transport)
        // Aggregates can contain Stillmic, which would feed the output back into the input.
        if transport == kAudioDeviceTransportTypeAggregate || transport == kAudioDeviceTransportTypeVirtual { return nil }
        let channels = max(1, inputChannelCount(id))
        return Mic(id: id, uid: uid, name: name, priority: transportPriority(transport), channels: channels)
    }
}

private func isRunningSomewhere(_ id: AudioObjectID, unknownDefault: Bool = false) -> Bool {
    guard id != 0 else { return false }
    var a = address(kAudioDevicePropertyDeviceIsRunningSomewhere)
    var value: UInt32 = 0
    var n = UInt32(MemoryLayout<UInt32>.size)
    let st = AudioObjectGetPropertyData(id, &a, 0, nil, &n, &value)
    if st != noErr {
        return unknownDefault && isAlive(id)
    }
    return value != 0
}

enum MicPermission {
    case undetermined
    case denied
    case granted
}

// Lazily dlopen AVFAudio only when checking or requesting permission so AVFAudio and its
// Swift audio/media overlays never load while Stillmic is idle.
private var avfAudioLoaded = false
private func avAudioApplicationClass() -> AnyClass? {
    if !avfAudioLoaded {
        avfAudioLoaded = dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_LAZY) != nil
    }
    return NSClassFromString("AVAudioApplication")
}

private func micPermissionStatus() -> MicPermission {
    guard let cls = avAudioApplicationClass() else { return .granted }
    let sharedSel = NSSelectorFromString("sharedInstance")
    let permSel = NSSelectorFromString("recordPermission")
    guard let sharedMethod = class_getClassMethod(cls, sharedSel),
          let app = unsafeBitCast(
              method_getImplementation(sharedMethod),
              to: (@convention(c) (AnyClass, Selector) -> AnyObject?).self
          )(cls, sharedSel),
          let permMethod = class_getInstanceMethod(cls, permSel) else { return .granted }
    let perm = unsafeBitCast(
        method_getImplementation(permMethod),
        to: (@convention(c) (AnyObject, Selector) -> Int).self
    )(app, permSel)
    switch perm {
    case 0x64656e79: // 'deny'
        return .denied
    case 0x756e6474: // 'undt'
        return .undetermined
    default:         // 'grnt' (0x67726e74)
        return .granted
    }
}

private func requestMicPermission(_ completion: @escaping (Bool) -> Void) {
    guard let cls = avAudioApplicationClass() else {
        completion(false)
        return
    }
    let reqSel = NSSelectorFromString("requestRecordPermissionWithCompletionHandler:")
    guard let method = class_getClassMethod(cls, reqSel) else {
        completion(false)
        return
    }
    let fn = unsafeBitCast(
        method_getImplementation(method),
        to: (@convention(c) (AnyClass, Selector, @escaping @convention(block) (Bool) -> Void) -> Void).self
    )
    fn(cls, reqSel) { granted in
        DispatchQueue.main.async { completion(granted) }
    }
}

// MARK: - Status bar icons (pure CoreGraphics template bitmaps; avoids SFSymbols/CoreSVG/CoreGlyphs)

func makeWaveformIcon(slashed: Bool) -> NSImage {
    let px = 36
    let ctx = CGContext(
        data: nil,
        width: px,
        height: px,
        bitsPerComponent: 8,
        bytesPerRow: px,
        space: CGColorSpaceCreateDeviceGray(),
        bitmapInfo: CGImageAlphaInfo.alphaOnly.rawValue
    )!
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.setLineCap(.round)
    ctx.setStrokeColor(gray: 1, alpha: 1)
    ctx.setLineWidth(2.6)

    // 5 balanced vertical waveform bars centered in a 36x36 @2x canvas (18x18 pt).
    let bars: [(CGFloat, CGFloat)] = [
        (7.5, 6.0),
        (12.75, 14.0),
        (18.0, 22.0),
        (23.25, 14.0),
        (28.5, 6.0),
    ]
    for (x, h) in bars {
        let half = h * 0.5
        ctx.move(to: CGPoint(x: x, y: 18.0 - half))
        ctx.addLine(to: CGPoint(x: x, y: 18.0 + half))
    }
    ctx.strokePath()

    if slashed {
        // Clear a crisp channel along the diagonal, then draw the slash bar.
        ctx.setBlendMode(.clear)
        ctx.setLineWidth(5.4)
        ctx.move(to: CGPoint(x: 6.5, y: 29.5))
        ctx.addLine(to: CGPoint(x: 29.5, y: 6.5))
        ctx.strokePath()

        ctx.setBlendMode(.normal)
        ctx.setStrokeColor(gray: 1, alpha: 1)
        ctx.setLineWidth(2.6)
        ctx.move(to: CGPoint(x: 6.5, y: 29.5))
        ctx.addLine(to: CGPoint(x: 29.5, y: 6.5))
        ctx.strokePath()
    }

    let cg = ctx.makeImage()!
    let img = NSImage(cgImage: cg, size: NSSize(width: 18, height: 18))
    img.isTemplate = true
    img.accessibilityDescription = "Stillmic"
    return img
}

// MARK: - App

final class Controller: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private let defaults: UserDefaults
    private let pipeline: OpaquePointer?
    private var statusItem: NSStatusItem?
    private var updater: UpdateService?

    private lazy var iconEnabled = makeWaveformIcon(slashed: false)
    private lazy var iconDisabled = makeWaveformIcon(slashed: true)
    private var lastIconState: (enabled: Bool, active: Bool)?

    private var visible = AudioObjectID(0)
    private var activeMic: Mic?
    private var activeEngine = AudioObjectID(0)
    private var failed = false
    private var retryScheduled = false
    private var retryAttempts = 0
    private var menuOpen = false

    private var visibleListener: AudioObjectPropertyListenerBlock?
    private var visibleBufferListener: AudioObjectPropertyListenerBlock?
    private var micListener: AudioObjectPropertyListenerBlock?
    private var engineListener: AudioObjectPropertyListenerBlock?
    private var devicesListener: AudioObjectPropertyListenerBlock?
    private var restartListener: AudioObjectPropertyListenerBlock?
    private var wakeObserver: NSObjectProtocol?

    private var enabled: Bool {
        get { defaults.object(forKey: "enabled") as? Bool ?? true }
        set { defaults.set(newValue, forKey: "enabled") }
    }

    init(pipeline: OpaquePointer?, defaults: UserDefaults = .standard) {
        self.pipeline = pipeline
        self.defaults = defaults
    }

    func configureStateForTesting(
        visibleInstalled: Bool,
        activeMic: Mic? = nil,
        failed: Bool = false
    ) {
        self.visible = visibleInstalled ? 1 : 0
        self.activeMic = activeMic
        self.failed = failed
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        let menu = NSMenu()
        menu.delegate = self
        item.menu = menu
        statusItem = item
        if !CommandLine.arguments.contains("--no-updater") {
            let service = UpdateService(defaults: defaults, isCallActive: { [weak self] in
                self?.isCallActive ?? false
            })
            service.start()
            updater = service
        }
        if noAudio {
            updateIcon()
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                malloc_zone_pressure_relief(nil, 0)
            }
            return
        }

        // Stillmic is silent while this app isn't running, and idling costs nothing, so start at
        // login by default. Done once, so turning it off in the menu sticks. Skip when launched
        // directly from a mounted DMG or App Translocation so we never register a transient path.
        let bundlePath = Bundle.main.bundleURL.path
        let isTransientPath = bundlePath.hasPrefix("/Volumes/") || bundlePath.contains("/AppTranslocation/")
        if !isTransientPath, defaults.object(forKey: "loginConfigured") == nil {
            let service = SMAppService.mainApp
            if service.status == .enabled || service.status == .requiresApproval {
                defaults.set(true, forKey: "loginConfigured")
            } else {
                do {
                    try service.register()
                    defaults.set(true, forKey: "loginConfigured")
                } catch {
                    NSLog("Stillmic: initial login item registration failed: %@", error.localizedDescription)
                }
            }
        }

        if let pipeline {
            nn_pipeline_set_enabled(pipeline, enabled)
        }
        registerSystemListeners()
        wakeObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didWakeNotification, object: nil, queue: .main
        ) { [weak self] _ in
            self?.refreshDevices()
        }
        refreshDevices()

        let installed = driverVersion(at: URL(fileURLWithPath: installedDriver))
        let bundled = Bundle.main.url(forResource: "Stillmic", withExtension: "driver").flatMap(driverVersion(at:))

        // The menu bar icon is easy to miss on a first run, so offer the install once.
        if installed == nil, visible == 0,
           defaults.object(forKey: "offeredDriverInstall") == nil {
            defaults.set(true, forKey: "offeredDriverInstall")
            DispatchQueue.main.async { [weak self] in self?.installDriver() }
        } else if let installed, let bundled, installed < bundled,
                  defaults.integer(forKey: "offeredDriverUpdateVersion") != bundled {
            // An app update can't replace the system-folder driver by itself, so offer it once
            // per newer driver version instead of leaving a new app running on an old driver.
            defaults.set(bundled, forKey: "offeredDriverUpdateVersion")
            DispatchQueue.main.async { [weak self] in
                self?.runDriverInstall(
                    asking: "Update the Stillmic microphone?",
                    detail: "This update includes a newer Stillmic microphone. Until you update it, the app keeps using the older one. You can also do it later from the menu bar.",
                    action: "Update", cancel: "Later")
            }
        } else if installed != nil, defaults.object(forKey: "micPermissionRequested") == nil {
            DispatchQueue.main.async { [weak self] in self?.promptMicPermissionIfUndetermined() }
        }

        DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
            malloc_zone_pressure_relief(nil, 0)
        }
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if let updater, !updater.shouldTerminateNow() {
            return .terminateCancel
        }
        return .terminateNow
    }

    func applicationWillTerminate(_ notification: Notification) {
        updater?.stop()
        if let wakeObserver { NSWorkspace.shared.notificationCenter.removeObserver(wakeObserver) }
        removeSystemListeners()
        stopAudio()
        updater?.installStagedUpdateOnQuit()
    }

    private var isCallActive: Bool {
        activeMic != nil || (visible != 0 && isRunningSomewhere(visible, unknownDefault: true))
    }

    private func registerSystemListeners() {
        removeSystemListeners()
        let system = AudioObjectID(kAudioObjectSystemObject)

        let devicesBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.refreshDevices() }
        var devicesAddr = address(kAudioHardwarePropertyDevices)
        let st1 = AudioObjectAddPropertyListenerBlock(system, &devicesAddr, .main, devicesBlock)
        if st1 == noErr {
            devicesListener = devicesBlock
        } else {
            NSLog("Stillmic: failed to register device list listener (%d)", st1)
        }

        // After coreaudiod restarts, old registrations are invalidated and must be recreated.
        let restartBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.handleServiceRestart() }
        var restartAddr = address(kAudioHardwarePropertyServiceRestarted)
        let st2 = AudioObjectAddPropertyListenerBlock(system, &restartAddr, .main, restartBlock)
        if st2 == noErr {
            restartListener = restartBlock
        } else {
            NSLog("Stillmic: failed to register service restart listener (%d)", st2)
        }
    }

    private func removeSystemListeners() {
        let system = AudioObjectID(kAudioObjectSystemObject)
        if let block = devicesListener {
            var a = address(kAudioHardwarePropertyDevices)
            AudioObjectRemovePropertyListenerBlock(system, &a, .main, block)
            devicesListener = nil
        }
        if let block = restartListener {
            var a = address(kAudioHardwarePropertyServiceRestarted)
            AudioObjectRemovePropertyListenerBlock(system, &a, .main, block)
            restartListener = nil
        }
    }

    private func handleServiceRestart() {
        stopAudio()
        visible = 0
        visibleListener = nil
        retryAttempts = 0
        registerSystemListeners()
        refreshDevices()
    }

    /// Picks up driver installs and mics coming and going.
    private func refreshDevices() {
        let id = device(uid: visibleUID)
        if id != visible {
            var a = address(kAudioDevicePropertyDeviceIsRunningSomewhere)
            if visible != 0, let old = visibleListener, isAlive(visible) {
                AudioObjectRemovePropertyListenerBlock(visible, &a, .main, old)
            }
            visible = id
            visibleListener = nil
            if id != 0 {
                let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.sync() }
                let st = AudioObjectAddPropertyListenerBlock(id, &a, .main, block)
                if st == noErr {
                    visibleListener = block
                } else {
                    NSLog("Stillmic: failed to register visible device listener (%d)", st)
                }
            }
        }
        retryAttempts = 0
        sync()
    }

    private func preferredMic() -> Mic? {
        let mics = inputDevices()
        if let saved = defaults.string(forKey: "micUID"), let mic = mics.first(where: { $0.uid == saved }) {
            return mic
        }
        return mics.min(by: { $0.priority < $1.priority })
    }

    /// Audio runs only while an app is reading Stillmic.
    private func sync() {
        let wanted = visible != 0 && isRunningSomewhere(visible) ? preferredMic() : nil
        let engine = wanted == nil ? 0 : device(uid: engineUID)
        if wanted?.id == activeMic?.id && wanted?.uid == activeMic?.uid && engine == activeEngine && !failed {
            updateIcon()
            return
        }
        stopAudio()
        if let wanted {
            startAudio(wanted, engine: engine)
        } else {
            malloc_zone_pressure_relief(nil, 0)
            updater?.applyPendingUpdateIfIdle()
        }
        updateIcon()
    }

    private func selectedChannel(for mic: Mic) -> Int {
        guard mic.channels > 1,
              let map = defaults.dictionary(forKey: "micChannels") as? [String: Int],
              let ch = map[mic.uid], ch >= 0, ch <= mic.channels else { return 0 }
        return ch
    }

    private func setSelectedChannel(_ channel: Int, for uid: String) {
        var map = defaults.dictionary(forKey: "micChannels") as? [String: Int] ?? [:]
        map[uid] = channel
        defaults.set(map, forKey: "micChannels")
    }

    private func startAudio(_ mic: Mic, engine: AudioObjectID) {
        if let pipeline {
            nn_pipeline_set_channel(pipeline, Int32(selectedChannel(for: mic)))
            failed = (visible == 0 && engine == 0) || nn_pipeline_start(pipeline, mic.id, visible, engine) != noErr
        } else {
            failed = true
        }
        guard !failed else {
            scheduleRetry()
            return
        }
        retryAttempts = 0
        activeMic = mic
        activeEngine = engine

        let micBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.restartAudio() }
        micListener = micBlock
        var rateAddr = address(kAudioDevicePropertyNominalSampleRate)
        var aliveAddr = address(kAudioDevicePropertyDeviceIsAlive)
        var micBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeInput)
        AudioObjectAddPropertyListenerBlock(mic.id, &rateAddr, .main, micBlock)
        AudioObjectAddPropertyListenerBlock(mic.id, &aliveAddr, .main, micBlock)
        AudioObjectAddPropertyListenerBlock(mic.id, &micBufAddr, .main, micBlock)

        if let pipeline, nn_pipeline_using_shm(pipeline), visible != 0 {
            let visBufBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.restartAudio() }
            visibleBufferListener = visBufBlock
            var visBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeInput)
            AudioObjectAddPropertyListenerBlock(visible, &visBufAddr, .main, visBufBlock)
        } else if engine != 0 {
            let engineBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.restartAudio() }
            engineListener = engineBlock
            var engAliveAddr = address(kAudioDevicePropertyDeviceIsAlive)
            var engBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeOutput)
            AudioObjectAddPropertyListenerBlock(engine, &engAliveAddr, .main, engineBlock)
            AudioObjectAddPropertyListenerBlock(engine, &engBufAddr, .main, engineBlock)
        }
    }

    private func stopAudio() {
        if let mic = activeMic, let block = micListener, isAlive(mic.id) {
            var rateAddr = address(kAudioDevicePropertyNominalSampleRate)
            var aliveAddr = address(kAudioDevicePropertyDeviceIsAlive)
            var micBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeInput)
            AudioObjectRemovePropertyListenerBlock(mic.id, &rateAddr, .main, block)
            AudioObjectRemovePropertyListenerBlock(mic.id, &aliveAddr, .main, block)
            AudioObjectRemovePropertyListenerBlock(mic.id, &micBufAddr, .main, block)
        }
        if visible != 0, let block = visibleBufferListener, isAlive(visible) {
            var visBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeInput)
            AudioObjectRemovePropertyListenerBlock(visible, &visBufAddr, .main, block)
        }
        if activeEngine != 0, let block = engineListener, isAlive(activeEngine) {
            var engAliveAddr = address(kAudioDevicePropertyDeviceIsAlive)
            var engBufAddr = address(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeOutput)
            AudioObjectRemovePropertyListenerBlock(activeEngine, &engAliveAddr, .main, block)
            AudioObjectRemovePropertyListenerBlock(activeEngine, &engBufAddr, .main, block)
        }
        micListener = nil
        visibleBufferListener = nil
        engineListener = nil
        activeMic = nil
        activeEngine = 0
        failed = false
        if let pipeline {
            nn_pipeline_stop(pipeline)
        }
    }

    /// Another app may hold the mic exclusively, and its release raises no event to wake us.
    private func scheduleRetry() {
        guard !retryScheduled else { return }
        retryScheduled = true
        let delays: [TimeInterval] = [2, 5, 15, 30]
        let delay = delays[min(retryAttempts, delays.count - 1)]
        retryAttempts += 1
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self else { return }
            self.retryScheduled = false
            if self.failed { self.sync() }
        }
    }

    private func restartAudio() {
        stopAudio()
        sync()
    }

    private func updateIcon() {
        let active = activeMic != nil
        if let last = lastIconState, last.enabled == enabled, last.active == active { return }
        lastIconState = (enabled, active)
        guard let button = statusItem?.button else { return }
        button.image = enabled ? iconEnabled : iconDisabled
        button.appearsDisabled = !active
    }

    // MARK: Menu, built only when opened and torn down on close

    func menuWillOpen(_ menu: NSMenu) {
        menuOpen = true
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        let installed = driverVersion(at: URL(fileURLWithPath: installedDriver))
        let bundled = Bundle.main.url(forResource: "Stillmic", withExtension: "driver").flatMap(driverVersion(at:))
        let availableMics = inputDevices()
        let selected = preferredMic()
        populateMenu(
            menu,
            permission: micPermissionStatus(),
            availableMics: availableMics,
            selectedMic: selected,
            installedDriverVersion: installed,
            bundledDriverVersion: bundled,
            visibleRunning: isRunningSomewhere(visible)
        )
    }

    func populateMenu(
        _ menu: NSMenu,
        permission: MicPermission,
        availableMics: [Mic],
        selectedMic: Mic?,
        installedDriverVersion: Int?,
        bundledDriverVersion: Int?,
        visibleRunning: Bool = false
    ) {
        menu.removeAllItems()

        let status = NSMenuItem(
            title: statusText(
                permission: permission,
                hasPreferredMic: selectedMic != nil,
                visibleRunning: visibleRunning
            ),
            action: nil,
            keyEquivalent: ""
        )
        status.isEnabled = false
        menu.addItem(status)
        if permission == .denied {
            let privacy = NSMenuItem(title: "Open Microphone Settings…",
                                     action: #selector(openMicrophoneSettings), keyEquivalent: "")
            privacy.target = self
            menu.addItem(privacy)
        } else if permission == .undetermined {
            let grant = NSMenuItem(title: "Grant Microphone Access…",
                                   action: #selector(requestMicrophoneAccess), keyEquivalent: "")
            grant.target = self
            menu.addItem(grant)
        }
        menu.addItem(.separator())

        let toggle = NSMenuItem(title: "Noise Removal", action: #selector(toggleEnabled), keyEquivalent: "")
        toggle.target = self
        toggle.state = enabled ? .on : .off
        menu.addItem(toggle)

        let mics = NSMenu()
        let current = selectedMic?.uid
        if availableMics.isEmpty {
            let none = NSMenuItem(title: "No microphones found", action: nil, keyEquivalent: "")
            none.isEnabled = false
            mics.addItem(none)
        } else {
            for mic in availableMics {
                let item = NSMenuItem(title: mic.name, action: #selector(selectMic(_:)), keyEquivalent: "")
                item.target = self
                item.representedObject = mic.uid
                item.state = mic.uid == current ? .on : .off
                mics.addItem(item)
            }
        }
        let micItem = NSMenuItem(title: "Microphone", action: nil, keyEquivalent: "")
        micItem.submenu = mics
        menu.addItem(micItem)

        if let selectedMic, selectedMic.channels > 1 {
            let chMenu = NSMenu()
            let curCh = selectedChannel(for: selectedMic)
            let mix = NSMenuItem(title: "Mix (1 + 2)", action: #selector(selectChannel(_:)), keyEquivalent: "")
            mix.target = self
            mix.representedObject = (selectedMic.uid, 0)
            mix.state = curCh == 0 ? .on : .off
            chMenu.addItem(mix)
            for ch in 1...selectedMic.channels {
                let item = NSMenuItem(title: "Channel \(ch)", action: #selector(selectChannel(_:)), keyEquivalent: "")
                item.target = self
                item.representedObject = (selectedMic.uid, ch)
                item.state = curCh == ch ? .on : .off
                chMenu.addItem(item)
            }
            let chItem = NSMenuItem(title: "Input Channel", action: nil, keyEquivalent: "")
            chItem.submenu = chMenu
            menu.addItem(chItem)
        }

        let login = NSMenuItem(title: "Start at Login", action: #selector(toggleLogin), keyEquivalent: "")
        login.target = self
        login.state = SMAppService.mainApp.status == .enabled ? .on : .off
        menu.addItem(login)

        menu.addItem(.separator())
        addDriverItems(to: menu, installed: installedDriverVersion, bundled: bundledDriverVersion)
        if let updater {
            let check = NSMenuItem(title: "Check for Updates…",
                                   action: #selector(checkForUpdates), keyEquivalent: "")
            check.target = self
            check.isEnabled = updater.canCheckForUpdates
            menu.addItem(check)
        }

        menu.addItem(.separator())
        menu.addItem(NSMenuItem(title: "Quit Stillmic", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q"))
    }

    func menuDidClose(_ menu: NSMenu) {
        menuOpen = false
        // Defer teardown past the current turn so AppKit dispatches the clicked item's action first.
        DispatchQueue.main.async { [weak self, weak menu] in
            guard let self, !self.menuOpen, let menu else { return }
            menu.removeAllItems()
            malloc_zone_pressure_relief(nil, 0)
        }
    }

    @objc private func checkForUpdates() {
        updater?.checkForUpdates()
    }

    private func statusText(permission: MicPermission, hasPreferredMic: Bool, visibleRunning: Bool) -> String {
        if visible == 0 { return "Stillmic Mic is not installed" }
        if permission == .denied { return "Microphone access denied" }
        if permission == .undetermined { return "Microphone access needed" }
        if failed { return "Could not start audio" }
        if let activeMic { return (enabled ? "Cleaning " : "Passing through ") + activeMic.name }
        if visibleRunning && !hasPreferredMic { return "No microphone available" }
        return "Idle: no app is using Stillmic"
    }

    private func promptMicPermissionIfUndetermined() {
        defaults.set(true, forKey: "micPermissionRequested")
        guard micPermissionStatus() == .undetermined else { return }
        NSApp.activate(ignoringOtherApps: true)
        requestMicPermission { [weak self] _ in
            self?.sync()
        }
    }

    @objc private func requestMicrophoneAccess() {
        promptMicPermissionIfUndetermined()
    }

    // MARK: Virtual mic

    private func driverVersion(at url: URL) -> Int? {
        let plist = url.appendingPathComponent("Contents/Info.plist")
        guard let raw = NSDictionary(contentsOf: plist)?["CFBundleVersion"] as? String else { return nil }
        return Int(raw)
    }

    private func addDriverItems(to menu: NSMenu, installed: Int?, bundled: Int?) {
        if let bundled, installed == nil || installed! < bundled {
            let title = installed == nil ? "Install Stillmic Mic…" : "Update Stillmic Mic…"
            let item = NSMenuItem(title: title, action: #selector(installDriver), keyEquivalent: "")
            item.target = self
            menu.addItem(item)
        }
        if installed != nil {
            let item = NSMenuItem(title: "Uninstall Stillmic Mic…", action: #selector(uninstallDriver), keyEquivalent: "")
            item.target = self
            menu.addItem(item)
        }
    }

    @objc private func installDriver() {
        runDriverInstall(asking: "Install Stillmic Mic?", detail: nil, action: "Install", cancel: "Cancel")
    }

    private func runDriverInstall(asking title: String, detail: String?, action: String, cancel: String) {
        guard let source = Bundle.main.url(forResource: "Stillmic", withExtension: "driver")?.path else { return }
        guard confirm(title, detail: detail, action: action, cancel: cancel) else { return }
        let hal = (installedDriver as NSString).deletingLastPathComponent
        let dest = shellQuote(installedDriver)
        // Staged and backup names don't end in .driver, so coreaudiod ignores them. The working
        // driver is only moved once the new copy is verified, and comes back if the swap fails.
        let staged = shellQuote(installedDriver + ".new")
        let backup = shellQuote(installedDriver + ".old")
        #if STILLMIC_RELEASE_SIGNING
        let req = shellQuote("=identifier \"build.robin.stillmic.driver\" and anchor apple generic and certificate leaf[subject.OU] = \"\(releaseTeamID)\"")
        let verifyCmd = "/usr/bin/codesign --verify --strict -R \(req) \(staged)"
        #else
        let verifyCmd = "/usr/bin/codesign --verify --strict \(staged)"
        #endif
        if runPrivileged("/bin/mkdir -p \(shellQuote(hal)) && /bin/rm -rf \(staged) \(backup)"
            + " && /usr/bin/ditto \(shellQuote(source)) \(staged)"
            + " && /usr/sbin/chown -R root:wheel \(staged) && (/usr/bin/xattr -dr com.apple.quarantine \(staged) || true)"
            + " && { \(verifyCmd) || { /bin/rm -rf \(staged); exit 1; }; }"
            + " && (if [ -e \(dest) ]; then /bin/mv \(dest) \(backup); fi)"
            + " && { /bin/mv \(staged) \(dest) || { if [ -e \(backup) ]; then /bin/mv \(backup) \(dest); fi; exit 1; }; }"
            + " && /bin/rm -rf \(backup) && (/usr/bin/killall coreaudiod || true)") {
            // Request mic permission right after driver setup so the first call never hits a hidden TCC prompt.
            promptMicPermissionIfUndetermined()
        }
    }

    @objc private func uninstallDriver() {
        guard confirm("Uninstall Stillmic Mic?", detail: nil, action: "Uninstall", cancel: "Cancel") else { return }
        _ = runPrivileged("/bin/rm -rf \(shellQuote(installedDriver)) && (/usr/bin/killall coreaudiod || true)")
    }

    private func confirm(_ title: String, detail: String?, action: String, cancel: String) -> Bool {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = (detail.map { $0 + "\n\n" } ?? "")
            + "macOS asks for your password, and all audio on this Mac stops for a moment, "
            + "including any call in progress. Apps that were playing sound may need restarting, "
            + "and browser tabs may need reloading."
        alert.addButton(withTitle: action)
        alert.addButton(withTitle: cancel)
        let accepted = alert.runModal() == .alertFirstButtonReturn
        malloc_zone_pressure_relief(nil, 0)
        return accepted
    }

    private func shellQuote(_ value: String) -> String {
        "'" + value.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }

    // Run AppleScript out-of-process so OSA/Carbon frameworks don't permanently add ~15 MB to Stillmic's RAM.
    @discardableResult
    private func runPrivileged(_ command: String) -> Bool {
        let escaped = command
            .replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
            .replacingOccurrences(of: "\n", with: "\\n")
            .replacingOccurrences(of: "\r", with: "\\r")
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        process.arguments = ["-e", "do shell script \"\(escaped)\" with administrator privileges"]
        let errPipe = Pipe()
        process.standardOutput = FileHandle.nullDevice
        process.standardError = errPipe
        do {
            try process.run()
            process.waitUntilExit()
        } catch {
            showError("That didn't work", detail: error.localizedDescription)
            return false
        }
        guard process.terminationStatus != 0 else { return true }
        let message = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8)?
            .trimmingCharacters(in: .whitespacesAndNewlines) ?? "Unknown error"
        // -128 means the person cancelled the password prompt.
        if !message.contains("(-128)") {
            showError("That didn't work", detail: message)
        }
        return false
    }

    private func showError(_ title: String, detail: String) {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = detail
        alert.runModal()
        malloc_zone_pressure_relief(nil, 0)
    }

    @objc private func openMicrophoneSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func toggleEnabled() {
        enabled.toggle()
        if let pipeline {
            nn_pipeline_set_enabled(pipeline, enabled)
        }
        updateIcon()
    }

    @objc private func selectMic(_ sender: NSMenuItem) {
        defaults.set(sender.representedObject as? String, forKey: "micUID")
        retryAttempts = 0
        sync()
    }

    @objc private func selectChannel(_ sender: NSMenuItem) {
        guard let pair = sender.representedObject as? (String, Int) else { return }
        setSelectedChannel(pair.1, for: pair.0)
        if activeMic?.uid == pair.0, let pipeline {
            nn_pipeline_set_channel(pipeline, Int32(pair.1))
        }
    }

    @objc private func toggleLogin() {
        let service = SMAppService.mainApp
        do {
            if service.status == .enabled { try service.unregister() } else { try service.register() }
            defaults.set(true, forKey: "loginConfigured")
        } catch {
            NSLog("Stillmic: login item change failed: %@", error.localizedDescription)
        }
    }
}

// MARK: - Entry point

private let captureOnlyIndex = CommandLine.arguments.firstIndex(of: "--capture-only")

// Refuse a second live instance so two copies never fight over Stillmic Engine.
if !noAudio, captureOnlyIndex == nil, let bundleID = Bundle.main.bundleIdentifier {
    let running = NSRunningApplication.runningApplications(withBundleIdentifier: bundleID)
    if running.count > 1 {
        exit(0)
    }
}

private func weightsPath() -> String? {
    Bundle.main.path(forResource: "dfn3", ofType: "weights")
        ?? ProcessInfo.processInfo.environment["STILLMIC_WEIGHTS"]
}

guard let path = weightsPath(), let pipeline = nn_pipeline_create(path) else {
    fputs("Stillmic: could not load dfn3.weights\n", stderr)
    exit(1)
}

// `--capture-only <seconds>`: denoise the default-choice mic with no output, then report usage.
if let i = captureOnlyIndex {
    let rawSeconds = CommandLine.arguments.count > i + 1 ? Double(CommandLine.arguments[i + 1]) ?? 10 : 10
    let seconds = max(0.1, rawSeconds)
    let mics = inputDevices()
    guard let mic = mics.min(by: { $0.priority < $1.priority }),
          nn_pipeline_start(pipeline, mic.id, 0, 0) == noErr else {
        fputs("Stillmic: could not start capture\n", stderr)
        exit(1)
    }
    func cpuSeconds() -> Double {
        var r = rusage()
        getrusage(RUSAGE_SELF, &r)
        return Double(r.ru_utime.tv_sec) + Double(r.ru_utime.tv_usec) / 1e6
            + Double(r.ru_stime.tv_sec) + Double(r.ru_stime.tv_usec) / 1e6
    }
    Thread.sleep(forTimeInterval: 2)
    let start = cpuSeconds()
    Thread.sleep(forTimeInterval: seconds)
    let used = cpuSeconds() - start
    var info = rusage_info_current()
    withUnsafeMutablePointer(to: &info) {
        $0.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) {
            _ = proc_pid_rusage(getpid(), RUSAGE_INFO_CURRENT, $0)
        }
    }
    print(String(format: "%@: %.2f%% of one core, footprint %.1f MB", mic.name, used / seconds * 100,
                 Double(info.ri_phys_footprint) / 1_048_576))
    nn_pipeline_stop(pipeline)
    exit(0)
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let controller = Controller(pipeline: pipeline)
app.delegate = controller
app.run()
