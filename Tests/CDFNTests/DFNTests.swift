import CDFN
import Foundation
import XCTest

final class DFNTests: XCTestCase {
    private let root = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    private let hop = Int(DFN_HOP)

    private func engine() throws -> OpaquePointer {
        let path = root.appendingPathComponent("Resources/dfn3.weights").path
        return try XCTUnwrap(dfn_create(path))
    }

    private func samples(_ name: String) throws -> [Int16] {
        let url = URL(fileURLWithPath: #filePath).deletingLastPathComponent().appendingPathComponent("Fixtures/\(name)")
        let pcm = try Data(contentsOf: url).dropFirst(44)  // canonical WAV header
        return pcm.withUnsafeBytes { Array($0.bindMemory(to: Int16.self)) }
    }

    private func renderFloats(_ d: OpaquePointer, _ input: [Float], inPlace: Bool = false) -> [Float] {
        var output = [Float]()
        output.reserveCapacity(input.count)
        var x = [Float](repeating: 0, count: hop)
        var y = [Float](repeating: 0, count: hop)
        for start in stride(from: 0, to: input.count - hop + 1, by: hop) {
            for i in 0..<hop { x[i] = input[start + i] }
            if inPlace {
                dfn_process(d, x, &x)
                output.append(contentsOf: x)
            } else {
                dfn_process(d, x, &y)
                output.append(contentsOf: y)
            }
        }
        return output
    }

    private func render(_ d: OpaquePointer, _ input: [Int16]) -> [Int16] {
        let floats = input.map { Float($0) / 32768 }
        return renderFloats(d, floats).map { Int16(max(-1, min(1, $0)) * 32767) }
    }

    func testRejectsWrongWeightsFile() {
        XCTAssertNil(dfn_create(#filePath))
        XCTAssertNil(dfn_create("/nonexistent"))
        XCTAssertNil(nn_pipeline_create(#filePath))
        XCTAssertNil(nn_pipeline_create("/nonexistent"))
    }

    /// Aggressive uses libDF's default thresholds, so it must match the reference implementation.
    /// `reference.wav` is `bench/dftract` (deep_filter 0.5.6) run on `input.wav`.
    func testAggressiveMatchesReference() throws {
        let d = try engine()
        defer { dfn_destroy(d) }
        dfn_set_mode(d, DFN_AGGRESSIVE)
        let output = render(d, try samples("input.wav"))
        let reference = try samples("reference.wav")
        XCTAssertEqual(output.count, reference.count)
        let worst = zip(output, reference).map { abs(Int($0) - Int($1)) }.max() ?? .max
        XCTAssertLessThanOrEqual(worst, 2)
        XCTAssertGreaterThan(reference.map { abs(Int($0)) }.max() ?? 0, 500, "fixture must contain speech-like signal")
    }

    func testStandardKeepsMoreThanAggressiveAndIsFinite() throws {
        let d = try engine()
        defer { dfn_destroy(d) }
        let input = try samples("input.wav").map { Float($0) / 32768 }
        let standard = renderFloats(d, input)
        XCTAssertTrue(standard.allSatisfy(\.isFinite), "standard mode produced non-finite output")
        dfn_reset(d)
        dfn_set_mode(d, DFN_AGGRESSIVE)
        let aggressive = renderFloats(d, input)
        XCTAssertTrue(aggressive.allSatisfy(\.isFinite), "aggressive mode produced non-finite output")
        let energy = { (x: [Float]) in x.reduce(0.0) { $0 + Double($1) * Double($1) } }
        XCTAssertGreaterThanOrEqual(energy(standard), energy(aggressive))
    }

    func testInPlaceMatchesOutOfPlace() throws {
        let d1 = try engine()
        let d2 = try engine()
        defer { dfn_destroy(d1); dfn_destroy(d2) }
        let input = try samples("input.wav").map { Float($0) / 32768 }
        let outOfPlace = renderFloats(d1, input, inPlace: false)
        let inPlace = renderFloats(d2, input, inPlace: true)
        XCTAssertEqual(outOfPlace, inPlace)
    }

    func testSilenceStaysSilent() throws {
        let d = try engine()
        defer { dfn_destroy(d) }
        XCTAssertTrue(render(d, [Int16](repeating: 0, count: hop * 50)).allSatisfy { $0 == 0 })
    }

    func testNaNInputDoesNotPoisonEngine() throws {
        let d = try engine()
        defer { dfn_destroy(d) }
        let input = try samples("input.wav").map { Float($0) / 32768 }
        let slice = Array(input.prefix(hop * 40))
        var nanHop = [Float](repeating: 0, count: hop)
        nanHop[17] = .nan
        var out = [Float](repeating: 1, count: hop)

        _ = renderFloats(d, slice)
        dfn_process(d, nanHop, &out)
        XCTAssertTrue(out.allSatisfy { $0 == 0 }, "NaN hop must output silence")

        let after = renderFloats(d, slice)
        XCTAssertTrue(after.allSatisfy(\.isFinite), "engine state must remain finite after NaN input")
        let energy = after.reduce(0.0) { $0 + Double($1) * Double($1) }
        XCTAssertGreaterThan(energy, 0.01, "engine must still output speech after a NaN hop")
    }

    func testMuteFlushPreventsPreMuteSpeechReplay() throws {
        let d = try engine()
        defer { dfn_destroy(d) }
        let input = try samples("input.wav").map { Float($0) / 32768 }
        // Feed speech so lookahead and overlap buffers are full.
        _ = renderFloats(d, Array(input.prefix(hop * 80)))
        // Feed 1 second of digital silence (flushes lookahead + overlap, then resets).
        let mute = renderFloats(d, [Float](repeating: 0, count: hop * 100))
        // After the 3-hop flush, silence must be exact zeros.
        XCTAssertTrue(mute.dropFirst(hop * 3).allSatisfy { $0 == 0 })

        // Unmute with very quiet noise; first 3 hops must NOT replay loud pre-mute speech.
        let quiet = (0..<(hop * 3)).map { i in Float(sin(Double(i) * 0.1)) * 0.0005 }
        let resumed = renderFloats(d, quiet)
        let peak = resumed.map { abs($0) }.max() ?? 0
        XCTAssertLessThan(peak, 0.01, "pre-mute speech must not replay on unmute (got peak \(peak))")
    }

    func testPipelineClockDriftHasZeroDropouts() throws {
        let path = root.appendingPathComponent("Resources/dfn3.weights").path
        let p = try XCTUnwrap(nn_pipeline_create(path))
        defer { nn_pipeline_destroy(p) }
        nn_pipeline_set_enabled(p, false)

        for (burst, engineFrames) in [(128, 480), (480, 480), (512, 480), (512, 512), (1024, 480)] {
            for ppm in [-100.0, -20.0, -5.0, 20.0, 100.0] {
                nn_pipeline_stop(p)
                nn_pipeline_configure_ring(p, Int32(burst), Int32(engineFrames))
                let micIn = [Float](repeating: 0.1, count: burst)
                var engOut = [Float](repeating: 0, count: engineFrames * 2)

                let micStepSec = Double(burst) / (48000.0 * (1.0 + ppm * 1e-6))
                let engStepSec = Double(engineFrames) / 48000.0
                var nextMic = 0.0
                var nextEng = 0.0
                var primed = false
                var underruns = 0
                let simSeconds = 600.0  // 10 minutes per drift scenario

                while nextMic < simSeconds || nextEng < simSeconds {
                    if nextMic <= nextEng {
                        nn_pipeline_feed_48k(p, micIn, Int32(burst))
                        nextMic += micStepSec
                    } else {
                        let u = nn_pipeline_pull_stereo(p, &engOut, Int32(engineFrames))
                        if primed && u != 0 { underruns += 1 }
                        if !primed && engOut.contains(where: { $0 != 0 }) { primed = true }
                        nextEng += engStepSec
                    }
                }
                XCTAssertEqual(underruns, 0, "underruns for burst=\(burst) engine=\(engineFrames) ppm=\(ppm)")
            }
        }
    }

    func testPipelineRecoversImmediatelyFromStallBacklog() throws {
        let path = root.appendingPathComponent("Resources/dfn3.weights").path
        let p = try XCTUnwrap(nn_pipeline_create(path))
        defer { nn_pipeline_destroy(p) }
        nn_pipeline_set_enabled(p, false)
        nn_pipeline_configure_ring(p, 480, 480)

        let hopBuf = [Float](repeating: 0.25, count: hop)
        var stereo = [Float](repeating: 0, count: hop * 2)

        // Prime normally.
        for _ in 0..<4 { nn_pipeline_feed_48k(p, hopBuf, Int32(hop)) }
        XCTAssertEqual(nn_pipeline_pull_stereo(p, &stereo, Int32(hop)), 0)

        // Simulate a 500 ms engine stall (50 hops pushed without consumer pulling).
        for _ in 0..<50 { nn_pipeline_feed_48k(p, hopBuf, Int32(hop)) }
        XCTAssertGreaterThan(nn_pipeline_ring_fill(p), 20_000)

        // Single consumer pull should snap back near target_fill instead of taking minutes.
        XCTAssertEqual(nn_pipeline_pull_stereo(p, &stereo, Int32(hop)), 0)
        XCTAssertLessThanOrEqual(nn_pipeline_ring_fill(p), 1080)
    }

    func testLazyAVAudioApplicationRecordPermissionSelectorExists() throws {
        XCTAssertNotNil(dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_LAZY))
        let cls: AnyClass = try XCTUnwrap(NSClassFromString("AVAudioApplication"))
        let sharedSel = NSSelectorFromString("sharedInstance")
        let permSel = NSSelectorFromString("recordPermission")
        let reqSel = NSSelectorFromString("requestRecordPermissionWithCompletionHandler:")
        let sharedMethod = try XCTUnwrap(class_getClassMethod(cls, sharedSel))
        XCTAssertNotNil(class_getClassMethod(cls, reqSel))
        let app = try XCTUnwrap(
            unsafeBitCast(
                method_getImplementation(sharedMethod),
                to: (@convention(c) (AnyClass, Selector) -> AnyObject?).self
            )(cls, sharedSel)
        )
        let permMethod = try XCTUnwrap(class_getInstanceMethod(cls, permSel))
        let perm = unsafeBitCast(
            method_getImplementation(permMethod),
            to: (@convention(c) (AnyObject, Selector) -> Int).self
        )(app, permSel)
        // 'undt' (0x756e6474), 'deny' (0x64656e79), or 'grnt' (0x67726e74)
        XCTAssertTrue([0x756e6474, 0x64656e79, 0x67726e74].contains(perm), "Unexpected recordPermission raw value: \(perm)")
    }
}
