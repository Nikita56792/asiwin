// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "AsiWinInstaller",
    defaultLocalization: "ru",
    platforms: [
        .macOS(.v14)
    ],
    products: [
        .library(
            name: "AsiWinInstallerCore",
            targets: ["AsiWinInstallerCore"]
        ),
        .executable(
            name: "AsiWinInstaller",
            targets: ["AsiWinInstallerApp"]
        ),
        .executable(
            name: "AsiWinUsbSetup",
            targets: ["AsiWinUsbSetupApp"]
        )
    ],
    targets: [
        .target(
            name: "AsiWinInstallerCore",
            path: "Sources/AsiWinInstallerCore",
            swiftSettings: [
                .swiftLanguageMode(.v5)
            ]
        ),
        .executableTarget(
            name: "AsiWinInstallerApp",
            dependencies: ["AsiWinInstallerCore"],
            path: "Sources/AsiWinInstallerApp",
            swiftSettings: [
                .swiftLanguageMode(.v5)
            ]
        ),
        .executableTarget(
            name: "AsiWinUsbSetupApp",
            dependencies: ["AsiWinInstallerCore"],
            path: "Sources/AsiWinUsbSetupApp",
            swiftSettings: [
                .swiftLanguageMode(.v5)
            ]
        ),
        .testTarget(
            name: "AsiWinInstallerCoreTests",
            dependencies: ["AsiWinInstallerCore"],
            path: "Tests/AsiWinInstallerCoreTests",
            swiftSettings: [
                .swiftLanguageMode(.v5)
            ]
        )
    ]
)
