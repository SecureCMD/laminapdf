// swift-tools-version:5.9
// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Swift package for LeyendaPDF. CLeyendaPDF.xcframework is built by build-xcframework.sh.
import PackageDescription

let package = Package(
    name: "LeyendaPDF",
    platforms: [.macOS(.v13), .iOS(.v16)],
    products: [
        .library(name: "LeyendaPDF", targets: ["LeyendaPDF"]),
    ],
    targets: [
        .binaryTarget(name: "CLeyendaPDF", path: "CLeyendaPDF.xcframework"),
        .target(
            name: "LeyendaPDF",
            dependencies: ["CLeyendaPDF"],
            linkerSettings: [.linkedLibrary("c++"), .linkedFramework("Metal"), .linkedFramework("Foundation"),
                             .linkedFramework("CoreText"), .linkedFramework("CoreFoundation")]
        ),
        .testTarget(name: "LeyendaPDFTests", dependencies: ["LeyendaPDF"]),
    ]
)
