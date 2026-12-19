import AppKit
import Darwin
import Foundation
import Security
import StillmicCore

/// Zero-dependency native updater compatible with Sparkle 2's Ed25519-signed `appcast.xml` feed.
/// All network, TLS, Ed25519, XML, DMG, and code-signature work executes in short-lived
/// `--updater-worker` / `--apply-update` child processes (before AppKit initializes) so CFNetwork,
/// HTTPStorages, Security, and CryptoKit never dirty a single page in the resident menu bar app.
final class UpdateService {
    private static let autoCheckKey = "SUEnableAutomaticChecks"
    private static let autoDownloadKey = "SUAutomaticallyUpdate"
    private static let lastCheckKey = "SULastCheckTime"
    private static let checkInterval: TimeInterval = 24 * 60 * 60
    private static let retryInterval: TimeInterval = 60 * 60
    private static let maxFeedBytes: Int64 = 512 * 1_024
    private static let maxArchiveBytes: Int64 = 50 * 1_024 * 1_024
    private static let expectedTeamID = "5S5288W3R7"
    private static let expectedBundleID = "build.robin.stillmic"

    private let defaults: UserDefaults
    private let isCallActive: () -> Bool
    private var scheduleTimer: Timer?
    private var wakeObserver: NSObjectProtocol?
    private var operationInFlight = false
    private var stagedAppURL: URL?
    private var stagedBuild: Int?
    private var pendingAutoInstall = false
    private var terminatingForUpdate = false
    private var relaunchOnTermination = false
    private var promptedBuild: Int?
    private var replacementLaunched = false

    private(set) var canCheckForUpdates = true

    private var automaticallyChecksForUpdates: Bool {
        defaults.object(forKey: Self.autoCheckKey) as? Bool ?? true
    }

    private var automaticallyDownloadsUpdates: Bool {
        defaults.object(forKey: Self.autoDownloadKey) as? Bool ?? true
    }

    init(defaults: UserDefaults = .standard, isCallActive: @escaping () -> Bool) {
        self.defaults = defaults
        self.isCallActive = isCallActive
    }

    deinit {
        stop()
    }

    func start() {
        if wakeObserver == nil {
            wakeObserver = NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.didWakeNotification,
                object: nil,
                queue: .main
            ) { [weak self] _ in
                guard let self, self.automaticallyChecksForUpdates else { return }
                self.scheduleNextAutomaticCheck()
            }
        }
        scheduleNextAutomaticCheck()
    }

    func stop() {
        scheduleTimer?.invalidate()
        scheduleTimer = nil
        if let wakeObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(wakeObserver)
            self.wakeObserver = nil
        }
    }

    func checkForUpdates() {
        performCheck(userInitiated: true)
    }

    /// Called whenever a call ends; applies any deferred automatic or user-approved update.
    func applyPendingUpdateIfIdle() {
        guard pendingAutoInstall, !isCallActive(), !replacementLaunched,
              let stagedAppURL, stagedBuild != nil,
              FileManager.default.fileExists(atPath: stagedAppURL.path) else { return }
        pendingAutoInstall = false
        requestUpdateTermination()
    }

    /// Re-checks call activity at the NSApplication termination boundary so a call starting
    /// between the idle check and quit cancels an update-initiated termination.
    func shouldTerminateNow() -> Bool {
        guard terminatingForUpdate else { return true }
        terminatingForUpdate = false
        if isCallActive() {
            relaunchOnTermination = false
            pendingAutoInstall = true
            return false
        }
        return true
    }

    /// Applies any background-staged update once Stillmic is actually terminating.
    func installStagedUpdateOnQuit() {
        guard !replacementLaunched,
              let stagedAppURL, let stagedBuild,
              FileManager.default.fileExists(atPath: stagedAppURL.path) else { return }
        let shouldRelaunch = relaunchOnTermination
        relaunchOnTermination = false
        _ = launchReplacementHelper(stagedApp: stagedAppURL, expectedBuild: stagedBuild, relaunch: shouldRelaunch)
    }

    private func requestUpdateTermination() {
        guard canReplaceCurrentBundle else { return }
        terminatingForUpdate = true
        relaunchOnTermination = true
        NSApp.terminate(nil)
    }

    private func scheduleNextAutomaticCheck(retryAfterFailure: Bool = false) {
        scheduleTimer?.invalidate()
        scheduleTimer = nil
        guard automaticallyChecksForUpdates else { return }

        let delay: TimeInterval
        if retryAfterFailure {
            delay = Self.retryInterval
        } else {
            let lastCheck = defaults.object(forKey: Self.lastCheckKey) as? Date ?? .distantPast
            let remaining = Self.checkInterval - Date().timeIntervalSince(lastCheck)
            // Never block launch; defer overdue checks by 30s.
            delay = max(30, remaining)
        }

        let timer = Timer(timeInterval: delay, repeats: false) { [weak self] _ in
            guard let self, self.automaticallyChecksForUpdates else { return }
            self.performCheck(userInitiated: false)
        }
        timer.tolerance = min(900, delay * 0.1)
        RunLoop.main.add(timer, forMode: .common)
        scheduleTimer = timer
    }

    private func clearStagedUpdate() {
        if let existing = stagedAppURL {
            try? FileManager.default.removeItem(at: existing.deletingLastPathComponent())
        }
        stagedAppURL = nil
        stagedBuild = nil
        pendingAutoInstall = false
    }

    private var feedURL: URL? {
        (Bundle.main.infoDictionary?["SUFeedURL"] as? String).flatMap(URL.init(string:))
    }

    private var publicKeyBase64: String? {
        Bundle.main.infoDictionary?["SUPublicEDKey"] as? String
    }

    private var currentBuild: Int {
        Int(Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "") ?? 0
    }

    private var currentVersion: String {
        Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "0.0.0"
    }

    private var canReplaceCurrentBundle: Bool {
        let currentApp = Bundle.main.bundleURL
        let parentDir = currentApp.deletingLastPathComponent().path
        return currentApp.pathExtension == "app"
            && FileManager.default.isWritableFile(atPath: parentDir)
            && FileManager.default.isWritableFile(atPath: currentApp.path)
    }

    private func performCheck(userInitiated: Bool) {
        guard !operationInFlight else { return }
        guard let feedURL, let publicKey = publicKeyBase64, !publicKey.isEmpty,
              let executableURL = Bundle.main.executableURL else {
            if userInitiated {
                showAlert(
                    title: "Update check unavailable",
                    message: "This build of Stillmic is not configured with a signed update feed.",
                    primaryTitle: "OK"
                )
            }
            return
        }

        operationInFlight = true
        canCheckForUpdates = false
        let build = currentBuild

        DispatchQueue.global(qos: userInitiated ? .userInitiated : .utility).async { [weak self] in
            let args = ["--updater-worker", "check", feedURL.absoluteString, publicKey, "\(build)"]
            let result: WorkerCheckResult = Self.runWorkerJSON(executableURL: executableURL, arguments: args)
                ?? WorkerCheckResult(item: nil, error: "Update worker exited unexpectedly.")

            DispatchQueue.main.async {
                guard let self else { return }
                if let error = result.error {
                    NSLog("Stillmic: update check failed: %@", error)
                    self.operationInFlight = false
                    self.canCheckForUpdates = true
                    self.scheduleNextAutomaticCheck(retryAfterFailure: !userInitiated)
                    if userInitiated {
                        self.showAlert(
                            title: "Could not check for updates",
                            message: error,
                            primaryTitle: "OK"
                        )
                    }
                    return
                }

                self.defaults.set(Date(), forKey: Self.lastCheckKey)
                self.scheduleNextAutomaticCheck()
                self.handleCheckResult(result.item, publicKey: publicKey, userInitiated: userInitiated)
            }
        }
    }

    private func handleCheckResult(_ item: AppcastItem?, publicKey: String, userInitiated: Bool) {
        guard let item else {
            operationInFlight = false
            canCheckForUpdates = true
            if userInitiated {
                showAlert(
                    title: "You're up to date!",
                    message: "Stillmic \(currentVersion) is currently the newest version available.",
                    primaryTitle: "OK"
                )
            }
            return
        }

        if !userInitiated {
            if automaticallyDownloadsUpdates, canReplaceCurrentBundle {
                if stagedBuild == item.build,
                   let existing = stagedAppURL,
                   FileManager.default.fileExists(atPath: existing.path) {
                    operationInFlight = false
                    canCheckForUpdates = true
                    installOrDefer(stagedApp: existing, build: item.build, downloadURL: item.downloadURL)
                    return
                }
                downloadAndStage(item: item, publicKey: publicKey, userInitiated: false)
                return
            }
            operationInFlight = false
            canCheckForUpdates = true
            guard promptedBuild != item.build else { return }
            promptedBuild = item.build
            promptForUpdate(item: item, publicKey: publicKey)
            return
        }

        operationInFlight = false
        canCheckForUpdates = true
        promptedBuild = item.build
        promptForUpdate(item: item, publicKey: publicKey)
    }

    private func promptForUpdate(item: AppcastItem, publicKey: String) {
        let notes = item.releaseNotes.isEmpty ? "" : "\n\nWhat's new:\n\(item.releaseNotes)"
        if !canReplaceCurrentBundle {
            let install = showAlert(
                title: "A new version of Stillmic is available",
                message: "Stillmic \(item.shortVersion) is available (you have \(currentVersion)). Move Stillmic to Applications for automatic installs, or download the update directly.\(notes)",
                primaryTitle: "Download Update",
                secondaryTitle: "Later"
            )
            if install {
                NSWorkspace.shared.open(item.downloadURL)
            }
            return
        }

        let install = showAlert(
            title: "A new version of Stillmic is available",
            message: "Stillmic \(item.shortVersion) is available (you have \(currentVersion)).\(notes)",
            primaryTitle: "Install and Relaunch",
            secondaryTitle: "Later"
        )
        guard install, !operationInFlight else { return }

        if let stagedAppURL, stagedBuild == item.build,
           FileManager.default.fileExists(atPath: stagedAppURL.path) {
            installOrDefer(stagedApp: stagedAppURL, build: item.build, downloadURL: item.downloadURL, userInitiated: true)
        } else {
            operationInFlight = true
            canCheckForUpdates = false
            downloadAndStage(item: item, publicKey: publicKey, userInitiated: true)
        }
    }

    private func downloadAndStage(item: AppcastItem, publicKey: String, userInitiated: Bool) {
        guard let executableURL = Bundle.main.executableURL else {
            operationInFlight = false
            canCheckForUpdates = true
            return
        }
        clearStagedUpdate()

        DispatchQueue.global(qos: userInitiated ? .userInitiated : .utility).async { [weak self] in
            let args = [
                "--updater-worker", "stage",
                item.downloadURL.absoluteString,
                item.edSignature,
                publicKey,
                "\(item.build)",
            ]
            let result: WorkerStageResult = Self.runWorkerJSON(executableURL: executableURL, arguments: args)
                ?? WorkerStageResult(stagedAppPath: nil, error: "Update download worker exited unexpectedly.")

            DispatchQueue.main.async {
                guard let self else { return }
                self.operationInFlight = false
                self.canCheckForUpdates = true
                if let error = result.error {
                    NSLog("Stillmic: update install failed: %@", error)
                    self.clearStagedUpdate()
                    if userInitiated {
                        self.showAlert(
                            title: "Update could not be installed",
                            message: error,
                            primaryTitle: "OK"
                        )
                    } else {
                        self.scheduleNextAutomaticCheck(retryAfterFailure: true)
                    }
                    return
                }
                guard let path = result.stagedAppPath else { return }
                let stagedURL = URL(fileURLWithPath: path)
                self.stagedAppURL = stagedURL
                self.stagedBuild = item.build
                self.installOrDefer(stagedApp: stagedURL, build: item.build, downloadURL: item.downloadURL, userInitiated: userInitiated)
            }
        }
    }

    private func installOrDefer(stagedApp: URL, build: Int, downloadURL: URL, userInitiated: Bool = false) {
        if isCallActive() {
            pendingAutoInstall = true
            if userInitiated {
                showAlert(
                    title: "Update ready",
                    message: "Stillmic is currently in use on a call and will install the update automatically as soon as your microphone becomes idle.",
                    primaryTitle: "OK"
                )
            }
            return
        }
        if canReplaceCurrentBundle {
            requestUpdateTermination()
        } else if userInitiated {
            let download = showAlert(
                title: "Move Stillmic to Applications to auto-update",
                message: "Stillmic cannot replace itself at \(Bundle.main.bundleURL.path). You can download the latest release directly instead.",
                primaryTitle: "Download Update",
                secondaryTitle: "Cancel"
            )
            if download {
                NSWorkspace.shared.open(downloadURL)
            }
        }
    }

    @discardableResult
    private func showAlert(title: String, message: String, primaryTitle: String, secondaryTitle: String? = nil) -> Bool {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = message
        alert.addButton(withTitle: primaryTitle)
        if let secondaryTitle {
            alert.addButton(withTitle: secondaryTitle)
        }
        let response = alert.runModal()
        malloc_zone_pressure_relief(nil, 0)
        return response == .alertFirstButtonReturn
    }

    @discardableResult
    private func launchReplacementHelper(stagedApp: URL, expectedBuild: Int, relaunch: Bool) -> Bool {
        guard !replacementLaunched,
              canReplaceCurrentBundle,
              let executableURL = Bundle.main.executableURL else { return false }
        let currentApp = Bundle.main.bundleURL
        let pid = ProcessInfo.processInfo.processIdentifier

        let process = Process()
        process.executableURL = executableURL
        process.arguments = [
            "--apply-update",
            "\(pid)",
            stagedApp.path,
            currentApp.path,
            stagedApp.deletingLastPathComponent().path,
            "\(expectedBuild)",
            relaunch ? "1" : "0",
        ]
        process.standardInput = FileHandle.nullDevice
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
            replacementLaunched = true
            stagedAppURL = nil
            stagedBuild = nil
            pendingAutoInstall = false
            return true
        } catch {
            NSLog("Stillmic: failed to launch updater helper: %@", error.localizedDescription)
            return false
        }
    }

    private static func runWorkerJSON<T: Decodable>(executableURL: URL, arguments: [String]) -> T? {
        let process = Process()
        process.executableURL = executableURL
        process.arguments = arguments
        let outPipe = Pipe()
        process.standardInput = FileHandle.nullDevice
        process.standardOutput = outPipe
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            return nil
        }
        let data = outPipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return try? JSONDecoder().decode(T.self, from: data)
    }

    // MARK: - Out-of-process worker & atomic applier (executed before NSApplication starts)

    static func runHelperIfRequested(arguments: [String]) -> Int32? {
        if let code = runWorkerIfRequested(arguments: arguments) { return code }
        if let code = runApplierIfRequested(arguments: arguments) { return code }
        return nil
    }

    private struct WorkerCheckResult: Codable {
        let item: AppcastItem?
        let error: String?
    }

    private struct WorkerStageResult: Codable {
        let stagedAppPath: String?
        let error: String?
    }

    private static func writeJSON<T: Encodable>(_ value: T) {
        if let data = try? JSONEncoder().encode(value) {
            FileHandle.standardOutput.write(data)
        }
    }

    private static func runWorkerIfRequested(arguments: [String]) -> Int32? {
        guard arguments.count >= 2, arguments[1] == "--updater-worker" else { return nil }
        URLCache.shared = URLCache(memoryCapacity: 0, diskCapacity: 0)

        let mode = arguments.count >= 3 ? arguments[2] : ""
        switch mode {
        case "check":
            guard arguments.count == 6,
                  let feedURL = URL(string: arguments[3]),
                  feedURL.scheme?.lowercased() == "https",
                  let currentBuild = Int(arguments[5]) else {
                writeJSON(WorkerCheckResult(item: nil, error: "Invalid update check parameters."))
                return 1
            }
            let publicKey = arguments[4]
            do {
                let data = try fetchEphemeralSync(url: feedURL, maxBytes: maxFeedBytes)
                guard let verifiedXML = AppcastVerifier.verifiedFeedBytes(data, publicKeyBase64: publicKey) else {
                    throw UpdateError.invalidSignature("The update feed signature could not be verified.")
                }
                let items = try AppcastParser.parse(verifiedXML)
                let latest = AppcastParser.latestEligibleItem(
                    in: items,
                    currentBuild: currentBuild,
                    osVersion: ProcessInfo.processInfo.operatingSystemVersion
                )
                writeJSON(WorkerCheckResult(item: latest, error: nil))
                return 0
            } catch {
                writeJSON(WorkerCheckResult(item: nil, error: error.localizedDescription))
                return 1
            }

        case "stage":
            guard arguments.count == 7,
                  let downloadURL = URL(string: arguments[3]),
                  downloadURL.scheme?.lowercased() == "https",
                  let expectedBuild = Int(arguments[6]) else {
                writeJSON(WorkerStageResult(stagedAppPath: nil, error: "Invalid update staging parameters."))
                return 1
            }
            let edSignature = arguments[4]
            let publicKey = arguments[5]
            do {
                let staged = try fetchVerifyAndStage(
                    downloadURL: downloadURL,
                    edSignature: edSignature,
                    publicKey: publicKey,
                    expectedBuild: expectedBuild
                )
                writeJSON(WorkerStageResult(stagedAppPath: staged.path, error: nil))
                return 0
            } catch {
                writeJSON(WorkerStageResult(stagedAppPath: nil, error: error.localizedDescription))
                return 1
            }

        default:
            writeJSON(WorkerCheckResult(item: nil, error: "Unknown updater worker mode."))
            return 1
        }
    }

    private static func fetchVerifyAndStage(
        downloadURL: URL,
        edSignature: String,
        publicKey: String,
        expectedBuild: Int
    ) throws -> URL {
        let dmgData = try fetchEphemeralSync(url: downloadURL, maxBytes: maxArchiveBytes)
        guard AppcastVerifier.verifyArchiveData(dmgData, signatureBase64: edSignature, publicKeyBase64: publicKey) else {
            throw UpdateError.invalidSignature("The downloaded update archive failed Ed25519 signature verification.")
        }

        let fm = FileManager.default
        let stagingBase = fm.urls(for: .cachesDirectory, in: .userDomainMask)[0]
            .appendingPathComponent(expectedBundleID, isDirectory: true)
            .appendingPathComponent("staged-update", isDirectory: true)
        try fm.createDirectory(at: stagingBase, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])

        let attemptDir = stagingBase.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try fm.createDirectory(at: attemptDir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        var succeeded = false
        defer {
            if !succeeded {
                try? fm.removeItem(at: attemptDir)
            }
        }

        let dmgURL = attemptDir.appendingPathComponent("update.dmg")
        try dmgData.write(to: dmgURL, options: .atomic)
        defer { try? fm.removeItem(at: dmgURL) }

        let mountPoint = try mountDMG(at: dmgURL)
        defer { unmountDMG(mountPoint: mountPoint) }

        let sourceApp = mountPoint.appendingPathComponent("Stillmic.app")
        guard fm.fileExists(atPath: sourceApp.path) else {
            throw UpdateError.malformedArchive("The update image does not contain Stillmic.app.")
        }
        try verifyInstalledApp(at: sourceApp, expectedBuild: expectedBuild)

        let stagedApp = attemptDir.appendingPathComponent("Stillmic.app")
        try runProcess("/usr/bin/ditto", arguments: [sourceApp.path, stagedApp.path])
        try verifyInstalledApp(at: stagedApp, expectedBuild: expectedBuild)

        if let siblings = try? fm.contentsOfDirectory(at: stagingBase, includingPropertiesForKeys: nil) {
            for sibling in siblings where sibling != attemptDir {
                try? fm.removeItem(at: sibling)
            }
        }
        succeeded = true
        return stagedApp
    }

    private static func mountDMG(at url: URL) throws -> URL {
        let output = try runProcessOutput(
            "/usr/bin/hdiutil",
            arguments: ["attach", "-nobrowse", "-readonly", "-plist", url.path]
        )
        guard let plist = try PropertyListSerialization.propertyList(from: output, format: nil) as? [String: Any],
              let entities = plist["system-entities"] as? [[String: Any]],
              let mountPath = entities.compactMap({ $0["mount-point"] as? String }).first else {
            throw UpdateError.malformedArchive("Could not mount the update disk image.")
        }
        return URL(fileURLWithPath: mountPath)
    }

    private static func unmountDMG(mountPoint: URL) {
        _ = try? runProcess("/usr/bin/hdiutil", arguments: ["detach", "-quiet", mountPoint.path])
    }

    private static func verifyInstalledApp(at appURL: URL, expectedBuild: Int) throws {
        var staticCode: SecStaticCode?
        guard SecStaticCodeCreateWithPath(appURL as CFURL, [], &staticCode) == errSecSuccess,
              let staticCode else {
            throw UpdateError.invalidSignature("Could not read code signature of update.")
        }
        // Require a strict Developer ID Application signature from Robin's Apple Developer Team.
        let requirementString = """
            anchor apple generic and identifier "\(expectedBundleID)" \
            and certificate 1[field.1.2.840.113635.100.6.2.6] exists \
            and certificate leaf[field.1.2.840.113635.100.6.1.13] exists \
            and certificate leaf[subject.OU] = "\(expectedTeamID)"
            """
        var requirement: SecRequirement?
        guard SecRequirementCreateWithString(requirementString as CFString, [], &requirement) == errSecSuccess,
              let requirement else {
            throw UpdateError.invalidSignature("Internal signature requirement error.")
        }
        let flags = SecCSFlags(rawValue: kSecCSCheckAllArchitectures | kSecCSStrictValidate)
        let status = SecStaticCodeCheckValidity(staticCode, flags, requirement)
        guard status == errSecSuccess else {
            throw UpdateError.invalidSignature("Update failed macOS code-signature verification (\(status)).")
        }
        guard let bundle = Bundle(url: appURL),
              let buildString = bundle.infoDictionary?["CFBundleVersion"] as? String,
              let actualBuild = Int(buildString),
              actualBuild == expectedBuild else {
            throw UpdateError.invalidSignature("Update bundle build number does not match the signed feed.")
        }
    }

    /// Self-contained native update applier executed before `NSApplication` starts when invoked
    /// with `--apply-update <pid> <srcApp> <dstApp> <stageDir> <expectedBuild> <relaunch>`.
    private static func runApplierIfRequested(arguments: [String]) -> Int32? {
        guard arguments.count == 8,
              arguments[1] == "--apply-update",
              let pid = pid_t(arguments[2]),
              let expectedBuild = Int(arguments[6]) else { return nil }

        let srcPath = arguments[3]
        let dstPath = arguments[4]
        let stageDirPath = arguments[5]
        let relaunch = arguments[7] == "1"

        var exited = false
        for _ in 0..<200 {
            if kill(pid, 0) != 0 && errno == ESRCH {
                exited = true
                break
            }
            usleep(50_000)
        }

        let fm = FileManager.default
        let srcURL = URL(fileURLWithPath: srcPath)
        var installed = false
        if !exited {
            NSLog("Stillmic: update applier timed out waiting for pid %d to exit", pid)
        } else if !fm.fileExists(atPath: srcPath) {
            NSLog("Stillmic: staged update missing at %@", srcPath)
        } else {
            do {
                try verifyInstalledApp(at: srcURL, expectedBuild: expectedBuild)
                let swapResult = srcPath.withCString { srcCStr in
                    dstPath.withCString { dstCStr in
                        renamex_np(srcCStr, dstCStr, UInt32(RENAME_SWAP))
                    }
                }
                if swapResult == 0 {
                    installed = true
                    try? fm.removeItem(atPath: stageDirPath)
                } else {
                    // Cross-volume fallback: stage a copy on the destination volume, re-verify the
                    // exact destination-volume candidate, then swap atomically on that volume.
                    let dstURL = URL(fileURLWithPath: dstPath)
                    let tempDir = try fm.url(
                        for: .itemReplacementDirectory,
                        in: .userDomainMask,
                        appropriateFor: dstURL,
                        create: true
                    )
                    defer { try? fm.removeItem(at: tempDir) }
                    try? fm.setAttributes([.posixPermissions: 0o700], ofItemAtPath: tempDir.path)
                    let sameVolCopy = tempDir.appendingPathComponent(dstURL.lastPathComponent)
                    try runProcess("/usr/bin/ditto", arguments: [srcURL.path, sameVolCopy.path])
                    try verifyInstalledApp(at: sameVolCopy, expectedBuild: expectedBuild)
                    let sameVolSwap = sameVolCopy.path.withCString { s in
                        dstURL.path.withCString { d in
                            renamex_np(s, d, UInt32(RENAME_SWAP))
                        }
                    }
                    if sameVolSwap == 0 || (try? fm.replaceItemAt(dstURL, withItemAt: sameVolCopy)) != nil {
                        installed = true
                        try? fm.removeItem(atPath: stageDirPath)
                    } else {
                        NSLog("Stillmic: failed to swap update into %@", dstPath)
                    }
                }
            } catch {
                NSLog("Stillmic: refusing to install update: %@", error.localizedDescription)
                try? fm.removeItem(atPath: stageDirPath)
            }
        }

        if relaunch {
            let openProc = Process()
            openProc.executableURL = URL(fileURLWithPath: "/usr/bin/open")
            openProc.arguments = [dstPath]
            openProc.standardInput = FileHandle.nullDevice
            openProc.standardOutput = FileHandle.nullDevice
            openProc.standardError = FileHandle.nullDevice
            do {
                try openProc.run()
            } catch {
                NSLog("Stillmic: failed to relaunch %@: %@", dstPath, error.localizedDescription)
                return 1
            }
        }
        return installed ? 0 : 1
    }

    private static func runProcess(_ path: String, arguments: [String]) throws {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = arguments
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        try process.run()
        process.waitUntilExit()
        guard process.terminationStatus == 0 else {
            throw UpdateError.malformedArchive("System tool failed (\(path), status \(process.terminationStatus)).")
        }
    }

    private static func runProcessOutput(_ path: String, arguments: [String]) throws -> Data {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = arguments
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = FileHandle.nullDevice
        try process.run()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        guard process.terminationStatus == 0 else {
            throw UpdateError.malformedArchive("System tool failed (\(path), status \(process.terminationStatus)).")
        }
        return data
    }

    private static func fetchEphemeralSync(url: URL, maxBytes: Int64) throws -> Data {
        let config = URLSessionConfiguration.ephemeral
        config.httpCookieAcceptPolicy = .never
        config.httpShouldSetCookies = false
        config.urlCredentialStorage = nil
        config.urlCache = nil
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        config.timeoutIntervalForRequest = 15
        config.timeoutIntervalForResource = 60

        var request = URLRequest(url: url)
        request.setValue("Stillmic", forHTTPHeaderField: "User-Agent")

        return try BoundedURLFetcher.fetchSync(request: request, configuration: config, maxBytes: maxBytes)
    }
}

private enum UpdateError: LocalizedError {
    case network(String)
    case invalidSignature(String)
    case malformedArchive(String)

    var errorDescription: String? {
        switch self {
        case .network(let message), .invalidSignature(let message), .malformedArchive(let message):
            return message
        }
    }
}

private final class BoundedURLFetcher: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    private let maxBytes: Int64
    private let semaphore = DispatchSemaphore(value: 0)
    private var buffer = Data()
    private var failure: Error?
    private var result: Result<Data, Error>?

    private init(maxBytes: Int64) {
        self.maxBytes = maxBytes
    }

    static func fetchSync(
        request: URLRequest,
        configuration: URLSessionConfiguration,
        maxBytes: Int64
    ) throws -> Data {
        let fetcher = BoundedURLFetcher(maxBytes: maxBytes)
        let queue = OperationQueue()
        queue.maxConcurrentOperationCount = 1
        let session = URLSession(configuration: configuration, delegate: fetcher, delegateQueue: queue)
        defer { session.finishTasksAndInvalidate() }
        session.dataTask(with: request).resume()
        fetcher.semaphore.wait()
        return try (fetcher.result ?? .failure(UpdateError.network("Download did not complete."))).get()
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        if request.url?.scheme?.lowercased() == "https" {
            completionHandler(request)
        } else {
            failure = UpdateError.network("Refused insecure redirect.")
            completionHandler(nil)
        }
    }

    func urlSession(
        _ session: URLSession,
        dataTask: URLSessionDataTask,
        didReceive response: URLResponse,
        completionHandler: @escaping (URLSession.ResponseDisposition) -> Void
    ) {
        guard let http = response as? HTTPURLResponse,
              (200...299).contains(http.statusCode),
              http.url?.scheme?.lowercased() == "https" else {
            failure = UpdateError.network("Server returned an unexpected status.")
            completionHandler(.cancel)
            return
        }
        if response.expectedContentLength > maxBytes {
            failure = UpdateError.network("Downloaded payload exceeded size limit.")
            completionHandler(.cancel)
            return
        }
        completionHandler(.allow)
    }

    func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        if Int64(buffer.count) + Int64(data.count) > maxBytes {
            failure = UpdateError.network("Downloaded payload exceeded size limit.")
            buffer.removeAll(keepingCapacity: false)
            dataTask.cancel()
            return
        }
        buffer.append(data)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        if let failure {
            result = .failure(failure)
        } else if let error {
            result = .failure(error)
        } else {
            result = .success(buffer)
        }
        semaphore.signal()
    }
}
