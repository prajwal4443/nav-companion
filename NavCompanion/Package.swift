// swift-tools-version: 6.0

import PackageDescription

let package = Package(
    name: "NavCompanion",
    platforms: [
        .iOS(.v17),
        .macOS(.v14),
    ],
    products: [
        // The main app; xtool.yml names it as `product` and NavShare as its extension.
        .library(
            name: "NavCompanion",
            targets: ["NavCompanion"]
        ),
        // Share extension: "NavCompanion" in Google Maps' / Apple Maps' share sheet.
        .library(
            name: "NavShare",
            targets: ["NavShare"]
        ),
    ],
    targets: [
        .target(
            name: "NavCompanion",
            // The board's firmware image (NavFirmware/build.sh copies it in), installed over BLE from Settings.
            resources: [.copy("Firmware")]
        ),
        .target(
            name: "NavShare",
            // iOS finds ShareViewController by name (Info.plist), so no code references it: without -ObjC the linker
            // drops it and the extension has no code at all.
            linkerSettings: [.unsafeFlags(["-Xlinker", "-ObjC"])]
        ),
    ]
)
