// swift-tools-version:5.9
import PackageDescription

let package = Package(
    name: "Stillmic",
    platforms: [.macOS("15.0")],
    products: [.executable(name: "Stillmic", targets: ["Stillmic"])],
    targets: [
        .target(
            name: "CDFN",
            path: "Sources/CDFN",
            cSettings: [
                .define("ACCELERATE_NEW_LAPACK"),
                // Baseline for all Apple Silicon, so releases run on every M-series Mac.
                .unsafeFlags(["-O3", "-mcpu=apple-m1", "-ffp-contract=fast"], .when(configuration: .release)),
            ],
            linkerSettings: [
                .linkedFramework("Accelerate"),
                .linkedFramework("AudioToolbox"),
                .linkedFramework("CoreAudio"),
            ]
        ),
        .target(
            name: "StillmicCore",
            path: "Sources/StillmicCore"
        ),
        .executableTarget(
            name: "Stillmic",
            dependencies: ["CDFN", "StillmicCore"],
            path: "Sources/Stillmic",
            linkerSettings: [
                .linkedFramework("Security"),
                .linkedFramework("ServiceManagement"),
                .unsafeFlags(["-Xlinker", "-dead_strip"]),
            ]
        ),
        .testTarget(
            name: "CDFNTests",
            dependencies: ["CDFN", "StillmicCore"],
            path: "Tests/CDFNTests",
            exclude: ["Fixtures"]
        ),
        .testTarget(
            name: "StillmicUITests",
            dependencies: ["Stillmic", "StillmicCore"],
            path: "Tests/StillmicUITests"
        ),
    ]
)
