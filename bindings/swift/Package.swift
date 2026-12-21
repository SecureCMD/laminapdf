// swift-tools-version:5.9
// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Swift package for LaminaPDF. CLaminaPDF.xcframework is built by build-xcframework.sh.
import PackageDescription

let package = Package(
    name: "LaminaPDF",
    platforms: [.macOS(.v13), .iOS(.v16)],
    products: [
        .library(name: "LaminaPDF", targets: ["LaminaPDF"]),
    ],
    targets: [
        .binaryTarget(name: "CLaminaPDF", path: "CLaminaPDF.xcframework"),
        .target(
            name: "LaminaPDF",
            dependencies: ["CLaminaPDF"],
            linkerSettings: [.linkedLibrary("c++"), .linkedFramework("Metal"), .linkedFramework("Foundation")]
        ),
        .testTarget(name: "LaminaPDFTests", dependencies: ["LaminaPDF"]),
    ]
)
