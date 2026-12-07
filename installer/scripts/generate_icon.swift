#!/usr/bin/env swift
//
// generate_icon.swift
// Programmatic macOS Sonoma/Sequoia-grade AppIcon generator for AsiWin Installer.
// Zero external dependencies — uses AppKit, CoreGraphics, CoreText, and ImageIO.
//
// Usage:
//   swift generate_icon.swift [output_path/AppIcon.icns] [--preview-png path.png]
//

import AppKit
import CoreGraphics
import CoreText
import Foundation
import ImageIO
import UniformTypeIdentifiers

// MARK: - Color & Geometry Helpers

let sRGBColorSpace = CGColorSpace(name: CGColorSpace.sRGB)!

func rgba(_ r: CGFloat, _ g: CGFloat, _ b: CGFloat, _ a: CGFloat = 1.0) -> CGColor {
    CGColor(colorSpace: sRGBColorSpace, components: [r / 255.0, g / 255.0, b / 255.0, a])!
}

/// Builds a smooth Apple-style continuous squircle path (superellipse-like curvature)
/// fitting tightly inside `rect` with corner radius `r`.
func continuousSquirclePath(in rect: CGRect, cornerRadius r: CGFloat) -> CGPath {
    // Superellipse exponent n = 5 closely matches Apple's continuous corner curve.
    let path = CGMutablePath()
    let cx = rect.midX
    let cy = rect.midY
    let rx = rect.width * 0.5
    let ry = rect.height * 0.5

    // Map corner radius ratio into superellipse sharpness (Apple ~0.2237 -> n ~ 4.8)
    let ratio = max(0.05, min(0.49, r / min(rect.width, rect.height)))
    let n: Double = max(2.2, min(8.0, 1.08 / Double(ratio)))
    let exp = 2.0 / n
    let steps = 256

    for i in 0...steps {
        let theta = (Double(i) / Double(steps)) * 2.0 * Double.pi
        let cosT = cos(theta)
        let sinT = sin(theta)
        let x = cx + rx * CGFloat(copysign(pow(abs(cosT), exp), cosT))
        let y = cy + ry * CGFloat(copysign(pow(abs(sinT), exp), sinT))
        if i == 0 {
            path.move(to: CGPoint(x: x, y: y))
        } else {
            path.addLine(to: CGPoint(x: x, y: y))
        }
    }
    path.closeSubpath()
    return path
}

func drawLinearGradient(
    in ctx: CGContext,
    colors: [CGColor],
    locations: [CGFloat],
    start: CGPoint,
    end: CGPoint
) {
    guard let gradient = CGGradient(
        colorsSpace: sRGBColorSpace,
        colors: colors as CFArray,
        locations: locations
    ) else { return }
    ctx.drawLinearGradient(
        gradient,
        start: start,
        end: end,
        options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
    )
}

func drawRadialGradient(
    in ctx: CGContext,
    colors: [CGColor],
    locations: [CGFloat],
    center: CGPoint,
    startRadius: CGFloat,
    endRadius: CGFloat
) {
    guard let gradient = CGGradient(
        colorsSpace: sRGBColorSpace,
        colors: colors as CFArray,
        locations: locations
    ) else { return }
    ctx.drawRadialGradient(
        gradient,
        startCenter: center,
        startRadius: startRadius,
        endCenter: center,
        endRadius: endRadius,
        options: [.drawsAfterEndLocation]
    )
}

// MARK: - Master 1024x1024 Icon Renderer

func renderMasterIcon(size: Int = 1024) -> CGImage {
    let w = CGFloat(size)
    let h = CGFloat(size)

    guard let ctx = CGContext(
        data: nil,
        width: size,
        height: size,
        bitsPerComponent: 8,
        bytesPerRow: 0,
        space: sRGBColorSpace,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else {
        fatalError("Failed to create CGContext for icon rendering.")
    }

    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high

    // macOS HIG icon canvas: 824x824 squircle centered inside 1024x1024 (100px margin).
    let margin = w * (100.0 / 1024.0)
    let iconRect = CGRect(x: margin, y: margin, width: w - margin * 2, height: h - margin * 2)
    let squircleCorner = iconRect.width * 0.225
    let squircle = continuousSquirclePath(in: iconRect, cornerRadius: squircleCorner)

    // 1. Soft macOS ambient drop shadow under the squircle
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -18), blur: 36, color: rgba(2, 6, 20, 0.52))
    ctx.addPath(squircle)
    ctx.setFillColor(rgba(6, 12, 30, 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    // Clip all interior artwork to the continuous squircle
    ctx.saveGState()
    ctx.addPath(squircle)
    ctx.clip()

    // 2. Deep midnight -> royal indigo -> Fluent blue vertical/slight-diagonal gradient
    drawLinearGradient(
        in: ctx,
        colors: [
            rgba(5, 10, 26, 1.0),     // Top: Deep Midnight
            rgba(13, 27, 68, 1.0),    // Upper-mid: Royal Indigo
            rgba(14, 62, 148, 1.0),   // Lower-mid: Deep Fluent Cobalt
            rgba(0, 120, 212, 1.0),   // Bottom: Windows 11 Fluent Blue
        ],
        locations: [0.0, 0.36, 0.72, 1.0],
        start: CGPoint(x: iconRect.minX + iconRect.width * 0.15, y: iconRect.maxY),
        end: CGPoint(x: iconRect.maxX - iconRect.width * 0.15, y: iconRect.minY)
    )

    // 3. Atmospheric cyan & electric-indigo radial glow wells behind centerpiece
    let center = CGPoint(x: iconRect.midX, y: iconRect.midY + 6)
    drawRadialGradient(
        in: ctx,
        colors: [
            rgba(56, 189, 248, 0.42),
            rgba(14, 165, 233, 0.18),
            rgba(14, 165, 233, 0.0),
        ],
        locations: [0.0, 0.48, 1.0],
        center: center,
        startRadius: 20,
        endRadius: 360
    )

    // Subtle upper-left specular dome light (Sonoma/Sequoia glass polish)
    drawRadialGradient(
        in: ctx,
        colors: [
            rgba(186, 230, 253, 0.18),
            rgba(96, 165, 250, 0.05),
            rgba(255, 255, 255, 0.0),
        ],
        locations: [0.0, 0.5, 1.0],
        center: CGPoint(x: iconRect.minX + iconRect.width * 0.25, y: iconRect.maxY - iconRect.height * 0.15),
        startRadius: 10,
        endRadius: 420
    )

    // 4. Subtle Apple Silicon micro-circuit trace lines radiating cleanly from center
    ctx.saveGState()
    ctx.setLineCap(.round)
    ctx.setLineJoin(.round)
    let traceColor = rgba(125, 211, 252, 0.12)
    ctx.setStrokeColor(traceColor)
    ctx.setLineWidth(3.0)
    let traceAngles: [CGFloat] = [
        .pi * 0.25, .pi * 0.75, .pi * 1.25, .pi * 1.75
    ]
    for angle in traceAngles {
        let rStart: CGFloat = 248
        let rMid: CGFloat = 315
        let rEnd: CGFloat = 395
        let p0 = CGPoint(x: center.x + cos(angle) * rStart, y: center.y + sin(angle) * rStart)
        let p1 = CGPoint(x: center.x + cos(angle) * rMid, y: center.y + sin(angle) * rMid)
        let perpAngle = angle + (.pi / 8.0)
        let p2 = CGPoint(x: center.x + cos(perpAngle) * rEnd, y: center.y + sin(perpAngle) * rEnd)

        ctx.beginPath()
        ctx.move(to: p0)
        ctx.addLine(to: p1)
        ctx.addLine(to: p2)
        ctx.strokePath()

        // Tiny solder pad dot at elbow
        ctx.setFillColor(rgba(125, 211, 252, 0.22))
        ctx.fillEllipse(in: CGRect(x: p1.x - 4.5, y: p1.y - 4.5, width: 9, height: 9))
    }
    ctx.restoreGState()

    // 5. Sleek Glowing Cyan Accent Ring framing the Apple Silicon + Win11 core
    let ringRadius: CGFloat = 292.0
    let ringRect = CGRect(
        x: center.x - ringRadius,
        y: center.y - ringRadius,
        width: ringRadius * 2,
        height: ringRadius * 2
    )

    // Outer soft bloom halo
    ctx.saveGState()
    ctx.setShadow(offset: .zero, blur: 28, color: rgba(34, 211, 238, 0.72))
    ctx.setStrokeColor(rgba(56, 189, 248, 0.45))
    ctx.setLineWidth(11.0)
    ctx.strokeEllipse(in: ringRect)
    ctx.restoreGState()

    // Crisp metallic-cyan gradient ring stroke
    ctx.saveGState()
    ctx.addEllipse(in: ringRect)
    ctx.setLineWidth(5.5)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    drawLinearGradient(
        in: ctx,
        colors: [
            rgba(207, 250, 254, 0.95),  // Bright Ice Cyan highlight
            rgba(34, 211, 238, 0.85),   // Electric Cyan
            rgba(14, 165, 233, 0.35),   // Mid Azure
            rgba(103, 232, 249, 0.90),  // Lower-right accent glint
        ],
        locations: [0.0, 0.32, 0.68, 1.0],
        start: CGPoint(x: ringRect.minX, y: ringRect.maxY),
        end: CGPoint(x: ringRect.maxX, y: ringRect.minY)
    )
    ctx.restoreGState()

    // Subtle inner concentric hairline ring
    let innerRingR: CGFloat = 274.0
    ctx.saveGState()
    ctx.setStrokeColor(rgba(186, 230, 253, 0.16))
    ctx.setLineWidth(1.8)
    ctx.strokeEllipse(in: CGRect(
        x: center.x - innerRingR,
        y: center.y - innerRingR,
        width: innerRingR * 2,
        height: innerRingR * 2
    ))
    ctx.restoreGState()

    // 6. Apple Silicon Chip Die & Precision Pin Accents
    let dieSize: CGFloat = 356.0
    let dieRect = CGRect(
        x: center.x - dieSize * 0.5,
        y: center.y - dieSize * 0.5,
        width: dieSize,
        height: dieSize
    )

    // Draw 7 sleek metallic-cyan chip pins per side around the silicon substrate
    let pinsPerSide = 7
    let pinLength: CGFloat = 34.0
    let pinThickness: CGFloat = 11.0
    let pinSpan: CGFloat = dieSize * 0.68
    let pinSpacing = pinSpan / CGFloat(pinsPerSide - 1)
    let pinStartOffset = -pinSpan * 0.5

    func drawChipPin(rect: CGRect, vertical: Bool) {
        let pinPath = CGPath(roundedRect: rect, cornerWidth: 4.5, cornerHeight: 4.5, transform: nil)
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -2), blur: 6, color: rgba(2, 8, 23, 0.45))
        ctx.addPath(pinPath)
        ctx.clip()
        drawLinearGradient(
            in: ctx,
            colors: [
                rgba(224, 242, 254, 0.92),
                rgba(103, 232, 249, 0.80),
                rgba(56, 189, 248, 0.55),
            ],
            locations: [0.0, 0.5, 1.0],
            start: vertical ? CGPoint(x: rect.minX, y: rect.maxY) : CGPoint(x: rect.minX, y: rect.midY),
            end: vertical ? CGPoint(x: rect.maxX, y: rect.minY) : CGPoint(x: rect.maxX, y: rect.midY)
        )
        ctx.restoreGState()
    }

    for i in 0..<pinsPerSide {
        let offset = pinStartOffset + CGFloat(i) * pinSpacing
        // Top pins
        drawChipPin(
            rect: CGRect(
                x: center.x + offset - pinThickness * 0.5,
                y: dieRect.maxY - 6,
                width: pinThickness,
                height: pinLength
            ),
            vertical: true
        )
        // Bottom pins
        drawChipPin(
            rect: CGRect(
                x: center.x + offset - pinThickness * 0.5,
                y: dieRect.minY - pinLength + 6,
                width: pinThickness,
                height: pinLength
            ),
            vertical: true
        )
        // Left pins
        drawChipPin(
            rect: CGRect(
                x: dieRect.minX - pinLength + 6,
                y: center.y + offset - pinThickness * 0.5,
                width: pinLength,
                height: pinThickness
            ),
            vertical: false
        )
        // Right pins
        drawChipPin(
            rect: CGRect(
                x: dieRect.maxX - 6,
                y: center.y + offset - pinThickness * 0.5,
                width: pinLength,
                height: pinThickness
            ),
            vertical: false
        )
    }

    // Silicon package substrate body (dark frosted obsidian with subtle bevel)
    let diePath = continuousSquirclePath(in: dieRect, cornerRadius: 56.0)
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -14), blur: 28, color: rgba(2, 6, 23, 0.65))
    ctx.addPath(diePath)
    ctx.setFillColor(rgba(7, 16, 38, 0.92))
    ctx.fillPath()
    ctx.restoreGState()

    ctx.saveGState()
    ctx.addPath(diePath)
    ctx.clip()
    drawLinearGradient(
        in: ctx,
        colors: [
            rgba(22, 41, 86, 0.92),
            rgba(9, 19, 44, 0.95),
            rgba(6, 14, 34, 0.97),
        ],
        locations: [0.0, 0.45, 1.0],
        start: CGPoint(x: dieRect.minX, y: dieRect.maxY),
        end: CGPoint(x: dieRect.maxX, y: dieRect.minY)
    )
    // Subtle cyan inner glow on silicon substrate
    drawRadialGradient(
        in: ctx,
        colors: [
            rgba(56, 189, 248, 0.25),
            rgba(14, 165, 233, 0.0),
        ],
        locations: [0.0, 1.0],
        center: center,
        startRadius: 10,
        endRadius: 210
    )
    ctx.restoreGState()

    // Crisp metallic bezel border on silicon die
    ctx.saveGState()
    ctx.addPath(diePath)
    ctx.setLineWidth(3.0)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    drawLinearGradient(
        in: ctx,
        colors: [
            rgba(186, 230, 253, 0.72),
            rgba(56, 189, 248, 0.35),
            rgba(125, 211, 252, 0.55),
        ],
        locations: [0.0, 0.5, 1.0],
        start: CGPoint(x: dieRect.minX, y: dieRect.maxY),
        end: CGPoint(x: dieRect.maxX, y: dieRect.minY)
    )
    ctx.restoreGState()

    // Tiny Apple Silicon orientation pin-1 triangle marker in top-left corner of die
    ctx.saveGState()
    let tri = CGMutablePath()
    tri.move(to: CGPoint(x: dieRect.minX + 34, y: dieRect.maxY - 24))
    tri.addLine(to: CGPoint(x: dieRect.minX + 52, y: dieRect.maxY - 24))
    tri.addLine(to: CGPoint(x: dieRect.minX + 34, y: dieRect.maxY - 42))
    tri.closeSubpath()
    ctx.addPath(tri)
    ctx.setFillColor(rgba(103, 232, 249, 0.65))
    ctx.fillPath()
    ctx.restoreGState()

    // 7. Stylized Translucent 4-Pane Windows 11 Frosted Glass Window
    let gridSize: CGFloat = 236.0
    let paneGap: CGFloat = 14.0
    let paneSize = (gridSize - paneGap) * 0.5
    let paneRadius: CGFloat = 16.0
    let gridOriginX = center.x - gridSize * 0.5
    let gridOriginY = center.y - gridSize * 0.5

    // Coordinate note: CoreGraphics origin is bottom-left.
    // Row 1 (top) = y + paneSize + paneGap, Row 0 (bottom) = y
    struct PaneSpec {
        let rect: CGRect
        let topColor: CGColor
        let bottomColor: CGColor
        let highlightAlpha: CGFloat
    }

    let panes: [PaneSpec] = [
        // Top-Left pane (brightest icy frosted cyan-white glass)
        PaneSpec(
            rect: CGRect(x: gridOriginX, y: gridOriginY + paneSize + paneGap, width: paneSize, height: paneSize),
            topColor: rgba(240, 249, 255, 0.94),
            bottomColor: rgba(125, 211, 252, 0.80),
            highlightAlpha: 0.90
        ),
        // Top-Right pane (luminous sky azure glass)
        PaneSpec(
            rect: CGRect(x: gridOriginX + paneSize + paneGap, y: gridOriginY + paneSize + paneGap, width: paneSize, height: paneSize),
            topColor: rgba(186, 230, 253, 0.90),
            bottomColor: rgba(56, 189, 248, 0.78),
            highlightAlpha: 0.78
        ),
        // Bottom-Left pane (clean Fluent frosted sky blue)
        PaneSpec(
            rect: CGRect(x: gridOriginX, y: gridOriginY, width: paneSize, height: paneSize),
            topColor: rgba(165, 224, 252, 0.86),
            bottomColor: rgba(37, 150, 245, 0.78),
            highlightAlpha: 0.72
        ),
        // Bottom-Right pane (rich Fluent sapphire glass)
        PaneSpec(
            rect: CGRect(x: gridOriginX + paneSize + paneGap, y: gridOriginY, width: paneSize, height: paneSize),
            topColor: rgba(96, 195, 250, 0.84),
            bottomColor: rgba(2, 120, 215, 0.82),
            highlightAlpha: 0.65
        ),
    ]

    for pane in panes {
        let pPath = CGPath(
            roundedRect: pane.rect,
            cornerWidth: paneRadius,
            cornerHeight: paneRadius,
            transform: nil
        )

        // Soft glow & elevation shadow behind each frosted pane
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -6), blur: 16, color: rgba(0, 12, 36, 0.50))
        ctx.addPath(pPath)
        ctx.setFillColor(rgba(56, 189, 248, 0.35))
        ctx.fillPath()
        ctx.restoreGState()

        // Frosted glass gradient fill
        ctx.saveGState()
        ctx.addPath(pPath)
        ctx.clip()
        drawLinearGradient(
            in: ctx,
            colors: [pane.topColor, pane.bottomColor],
            locations: [0.0, 1.0],
            start: CGPoint(x: pane.rect.minX, y: pane.rect.maxY),
            end: CGPoint(x: pane.rect.maxX, y: pane.rect.minY)
        )

        // Diagonal specular frosted reflection sheen across top portion of pane
        let sheenRect = CGRect(
            x: pane.rect.minX - 10,
            y: pane.rect.midY + 6,
            width: pane.rect.width + 20,
            height: pane.rect.height * 0.55
        )
        drawLinearGradient(
            in: ctx,
            colors: [
                rgba(255, 255, 255, 0.42 * pane.highlightAlpha),
                rgba(255, 255, 255, 0.0),
            ],
            locations: [0.0, 1.0],
            start: CGPoint(x: sheenRect.minX, y: sheenRect.maxY),
            end: CGPoint(x: sheenRect.maxX, y: sheenRect.minY)
        )
        ctx.restoreGState()

        // Crisp frosted glass rim highlight
        ctx.saveGState()
        ctx.addPath(pPath)
        ctx.setLineWidth(2.2)
        ctx.setStrokeColor(rgba(255, 255, 255, 0.65 * pane.highlightAlpha))
        ctx.strokePath()
        ctx.restoreGState()
    }

    // 8. Subtle "DEV" Micro-Badge in the bottom-right corner of the squircle
    let badgeW: CGFloat = 136.0
    let badgeH: CGFloat = 54.0
    let badgeRect = CGRect(
        x: iconRect.maxX - badgeW - 58.0,
        y: iconRect.minY + 52.0,
        width: badgeW,
        height: badgeH
    )
    let badgePath = CGPath(
        roundedRect: badgeRect,
        cornerWidth: badgeH * 0.5,
        cornerHeight: badgeH * 0.5,
        transform: nil
    )

    // Badge drop shadow + dark frosted capsule
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -4), blur: 12, color: rgba(2, 6, 23, 0.55))
    ctx.addPath(badgePath)
    ctx.setFillColor(rgba(6, 15, 36, 0.84))
    ctx.fillPath()
    ctx.restoreGState()

    // Badge cyan rim stroke
    ctx.saveGState()
    ctx.addPath(badgePath)
    ctx.setLineWidth(2.4)
    ctx.setStrokeColor(rgba(103, 232, 249, 0.78))
    ctx.strokePath()
    ctx.restoreGState()

    // Crisp "DEV" typography centered inside the pill using CoreText
    ctx.saveGState()
    let font = CTFontCreateUIFontForLanguage(.system, 28.0, nil)
        ?? CTFontCreateWithName("SFProRounded-Bold" as CFString, 28.0, nil)
    let boldTraits = [kCTFontWeightTrait: 0.6] as CFDictionary
    let fontDesc = CTFontCopyFontDescriptor(font)
    let boldDesc = CTFontDescriptorCreateCopyWithAttributes(
        fontDesc,
        [kCTFontTraitsAttribute: boldTraits] as CFDictionary
    )
    let badgeFont = CTFontCreateWithFontDescriptor(boldDesc, 28.0, nil)

    let attrs: [NSAttributedString.Key: Any] = [
        NSAttributedString.Key(kCTFontAttributeName as String): badgeFont,
        NSAttributedString.Key(kCTForegroundColorAttributeName as String): rgba(224, 247, 255, 0.96),
        NSAttributedString.Key(kCTKernAttributeName as String): CGFloat(3.0),
    ]
    let attrStr = NSAttributedString(string: "DEV", attributes: attrs)
    let ctLine = CTLineCreateWithAttributedString(attrStr)
    var ascent: CGFloat = 0
    var descent: CGFloat = 0
    var leading: CGFloat = 0
    let textWidth = CGFloat(CTLineGetTypographicBounds(ctLine, &ascent, &descent, &leading))

    // Center visually (accounting for trailing kerning slightly)
    let textX = badgeRect.midX - (textWidth - 3.0) * 0.5
    let textY = badgeRect.midY - (ascent - descent) * 0.5
    ctx.textMatrix = .identity
    ctx.textPosition = CGPoint(x: textX, y: textY)
    CTLineDraw(ctLine, ctx)
    ctx.restoreGState()

    // 9. Crisp Soft Inner Highlight Border on the Squircle (Sonoma/Sequoia glass finish)
    let innerBorderRect = iconRect.insetBy(dx: 2.0, dy: 2.0)
    let innerSquircle = continuousSquirclePath(in: innerBorderRect, cornerRadius: squircleCorner - 1.5)
    ctx.saveGState()
    ctx.addPath(innerSquircle)
    ctx.setLineWidth(4.0)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    drawLinearGradient(
        in: ctx,
        colors: [
            rgba(255, 255, 255, 0.42),
            rgba(186, 230, 253, 0.16),
            rgba(56, 189, 248, 0.12),
            rgba(255, 255, 255, 0.24),
        ],
        locations: [0.0, 0.30, 0.75, 1.0],
        start: CGPoint(x: iconRect.midX, y: iconRect.maxY),
        end: CGPoint(x: iconRect.midX, y: iconRect.minY)
    )
    ctx.restoreGState()

    // End squircle clip
    ctx.restoreGState()

    guard let cgImage = ctx.makeImage() else {
        fatalError("Failed to materialize master 1024x1024 CGImage.")
    }
    return cgImage
}

// MARK: - Downsampling & PNG Export

func resizeImage(_ image: CGImage, to pixelSize: Int) -> CGImage {
    if image.width == pixelSize && image.height == pixelSize {
        return image
    }
    guard let ctx = CGContext(
        data: nil,
        width: pixelSize,
        height: pixelSize,
        bitsPerComponent: 8,
        bytesPerRow: 0,
        space: sRGBColorSpace,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else {
        fatalError("Failed to create resize context for \(pixelSize)px.")
    }
    ctx.interpolationQuality = .high
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.draw(image, in: CGRect(x: 0, y: 0, width: pixelSize, height: pixelSize))
    guard let scaled = ctx.makeImage() else {
        fatalError("Failed to create resized CGImage for \(pixelSize)px.")
    }
    return scaled
}

func writePNG(_ image: CGImage, to url: URL) throws {
    guard let dest = CGImageDestinationCreateWithURL(
        url as CFURL,
        UTType.png.identifier as CFString,
        1,
        nil
    ) else {
        throw NSError(
            domain: "AsiWinIconGen",
            code: 1,
            userInfo: [NSLocalizedDescriptionKey: "Could not open PNG destination at \(url.path)"]
        )
    }
    CGImageDestinationAddImage(dest, image, nil)
    if !CGImageDestinationFinalize(dest) {
        throw NSError(
            domain: "AsiWinIconGen",
            code: 2,
            userInfo: [NSLocalizedDescriptionKey: "Failed to write PNG at \(url.path)"]
        )
    }
}

// MARK: - Main Entrypoint

struct IconEntry {
    let filename: String
    let pixels: Int
}

let iconsetEntries: [IconEntry] = [
    IconEntry(filename: "icon_16x16.png", pixels: 16),
    IconEntry(filename: "icon_16x16@2x.png", pixels: 32),
    IconEntry(filename: "icon_32x32.png", pixels: 32),
    IconEntry(filename: "icon_32x32@2x.png", pixels: 64),
    IconEntry(filename: "icon_128x128.png", pixels: 128),
    IconEntry(filename: "icon_128x128@2x.png", pixels: 256),
    IconEntry(filename: "icon_256x256.png", pixels: 256),
    IconEntry(filename: "icon_256x256@2x.png", pixels: 512),
    IconEntry(filename: "icon_512x512.png", pixels: 512),
    IconEntry(filename: "icon_512x512@2x.png", pixels: 1024),
]

var outputPath = "AppIcon.icns"
var previewPNGPath: String? = nil

var argIndex = 1
while argIndex < CommandLine.arguments.count {
    let arg = CommandLine.arguments[argIndex]
    if arg == "--preview-png", argIndex + 1 < CommandLine.arguments.count {
        previewPNGPath = CommandLine.arguments[argIndex + 1]
        argIndex += 2
    } else if arg == "-h" || arg == "--help" {
        print("Usage: generate_icon.swift [output/AppIcon.icns] [--preview-png preview.png]")
        exit(0)
    } else {
        outputPath = arg
        argIndex += 1
    }
}

let fm = FileManager.default
let outputURL = URL(fileURLWithPath: outputPath).standardizedFileURL
let outputDir = outputURL.deletingLastPathComponent()

do {
    try fm.createDirectory(at: outputDir, withIntermediateDirectories: true)

    let masterImage = renderMasterIcon(size: 1024)

    if let preview = previewPNGPath {
        let previewURL = URL(fileURLWithPath: preview).standardizedFileURL
        try fm.createDirectory(at: previewURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try writePNG(masterImage, to: previewURL)
    }

    let tempRoot = fm.temporaryDirectory.appendingPathComponent("asiwin-iconset-\(UUID().uuidString)")
    let iconsetDir = tempRoot.appendingPathComponent("AppIcon.iconset")
    try fm.createDirectory(at: iconsetDir, withIntermediateDirectories: true)
    defer {
        try? fm.removeItem(at: tempRoot)
    }

    for entry in iconsetEntries {
        let resized = resizeImage(masterImage, to: entry.pixels)
        try writePNG(resized, to: iconsetDir.appendingPathComponent(entry.filename))
    }

    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
    process.arguments = ["-c", "icns", iconsetDir.path, "-o", outputURL.path]

    let stderrPipe = Pipe()
    process.standardError = stderrPipe
    try process.run()
    process.waitUntilExit()

    if process.terminationStatus != 0 {
        let errData = stderrPipe.fileHandleForReading.readDataToEndOfFile()
        let errText = String(data: errData, encoding: .utf8) ?? "unknown error"
        fputs("iconutil failed (\(process.terminationStatus)): \(errText)\n", stderr)
        exit(process.terminationStatus)
    }

    let attrs = try fm.attributesOfItem(atPath: outputURL.path)
    let fileSize = (attrs[.size] as? NSNumber)?.intValue ?? 0
    if fileSize <= 0 {
        fputs("Generated AppIcon.icns is empty at \(outputURL.path)\n", stderr)
        exit(1)
    }

    print("Generated \(outputURL.path) (\(fileSize) bytes, 10 iconset representations)")
} catch {
    fputs("Error generating AppIcon.icns: \(error.localizedDescription)\n", stderr)
    exit(1)
}
