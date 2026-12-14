import Cocoa

let outIcnsPath = CommandLine.arguments[1]

// Use PNG-native .icns OSTypes only (avoids legacy icp4/icp5 raw-bitmap misdecoding in macOS IconServices)
let entries: [(type: String, px: Int)] = [
    ("ic11", 32),   // 16x16@2x
    ("ic12", 64),   // 32x32@2x
    ("ic07", 128),  // 128x128
    ("ic13", 256),  // 128x128@2x
    ("ic08", 256),  // 256x256
    ("ic14", 512),  // 256x256@2x
    ("ic09", 512),  // 512x512
    ("ic10", 1024), // 512x512@2x
]

func makeSquirclePath(rect: NSRect) -> NSBezierPath {
    let r = rect.width * 0.225
    return NSBezierPath(roundedRect: rect, xRadius: r, yRadius: r)
}

func drawBackdrop(s: CGFloat, accentPrimary: NSColor, accentSecondary: NSColor) {
    let inset = s * 0.085
    let rect = NSRect(x: inset, y: inset, width: s - inset * 2, height: s - inset * 2)
    let squircle = makeSquirclePath(rect: rect)

    // Soft outer drop shadow for Launchpad / Dock depth
    NSGraphicsContext.saveGraphicsState()
    let outerShadow = NSShadow()
    outerShadow.shadowOffset = NSSize(width: 0, height: -s * 0.018)
    outerShadow.shadowBlurRadius = s * 0.045
    outerShadow.shadowColor = NSColor.black.withAlphaComponent(0.45)
    outerShadow.set()
    NSColor(calibratedRed: 0.09, green: 0.10, blue: 0.11, alpha: 1.0).setFill()
    squircle.fill()
    NSGraphicsContext.restoreGraphicsState()

    // Clip to squircle for layered dark glass interior
    NSGraphicsContext.saveGraphicsState()
    squircle.addClip()

    let baseGrad = NSGradient(
        starting: NSColor(calibratedRed: 0.17, green: 0.19, blue: 0.20, alpha: 1.0),
        ending: NSColor(calibratedRed: 0.06, green: 0.07, blue: 0.08, alpha: 1.0)
    )!
    baseGrad.draw(in: rect, angle: -90)

    // Subtle top Apple glass sheen
    let topGlowRect = NSRect(x: rect.minX - s * 0.15, y: rect.midY + s * 0.08, width: rect.width + s * 0.30, height: rect.height * 0.68)
    let topGrad = NSGradient(
        starting: NSColor.white.withAlphaComponent(0.085),
        ending: NSColor.white.withAlphaComponent(0.0)
    )!
    NSGraphicsContext.saveGraphicsState()
    NSBezierPath(ovalIn: topGlowRect).addClip()
    topGrad.draw(in: rect, angle: -90)
    NSGraphicsContext.restoreGraphicsState()

    // Smooth silky radial ambient glow behind center icon
    if let cg = NSGraphicsContext.current?.cgContext {
        let cs = CGColorSpaceCreateDeviceRGB()
        let colors = [
            accentPrimary.withAlphaComponent(0.28).cgColor,
            accentSecondary.withAlphaComponent(0.10).cgColor,
            accentSecondary.withAlphaComponent(0.0).cgColor
        ] as CFArray
        let locs: [CGFloat] = [0.0, 0.52, 1.0]
        if let rad = CGGradient(colorsSpace: cs, colors: colors, locations: locs) {
            let center = CGPoint(x: rect.midX, y: rect.midY - s * 0.02)
            cg.drawRadialGradient(rad, startCenter: center, startRadius: 0, endCenter: center, endRadius: s * 0.44, options: [])
        }
    }

    // Bottom subtle emerald edge reflection
    let botRect = NSRect(x: rect.minX, y: rect.minY, width: rect.width, height: rect.height * 0.24)
    let botGrad = NSGradient(
        starting: accentPrimary.withAlphaComponent(0.14),
        ending: accentPrimary.withAlphaComponent(0.0)
    )!
    botGrad.draw(in: botRect, angle: 90)

    NSGraphicsContext.restoreGraphicsState()

    // Crisp inner rim highlight
    let borderRect = rect.insetBy(dx: s * 0.004, dy: s * 0.004)
    let borderPath = makeSquirclePath(rect: borderRect)
    borderPath.lineWidth = max(1.0, s * 0.009)
    NSColor.white.withAlphaComponent(0.16).setStroke()
    borderPath.stroke()
}

func drawSymbolGradient(symbolName: String, pointSize: CGFloat, weight: NSFont.Weight, center: NSPoint, s: CGFloat, topColor: NSColor, bottomColor: NSColor) {
    guard let baseImg = NSImage(systemSymbolName: symbolName, accessibilityDescription: nil) else { return }
    let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
    let sym = baseImg.withSymbolConfiguration(cfg) ?? baseImg
    let sz = sym.size
    let drawRect = NSRect(x: center.x - sz.width / 2.0, y: center.y - sz.height / 2.0, width: sz.width, height: sz.height)

    let maskImg = NSImage(size: sz, flipped: false) { r in
        sym.draw(in: r)
        return true
    }

    let coloredImg = NSImage(size: sz, flipped: false) { r in
        let grad = NSGradient(starting: topColor, ending: bottomColor)!
        grad.draw(in: r, angle: -90)
        maskImg.draw(in: r, from: .zero, operation: .destinationIn, fraction: 1.0)
        return true
    }

    NSGraphicsContext.saveGraphicsState()
    let shadow = NSShadow()
    shadow.shadowOffset = NSSize(width: 0, height: -s * 0.020)
    shadow.shadowBlurRadius = s * 0.045
    shadow.shadowColor = NSColor.black.withAlphaComponent(0.55)
    shadow.set()
    coloredImg.draw(in: drawRect)
    NSGraphicsContext.restoreGraphicsState()
}

func renderMaster(px: Int) -> NSBitmapImageRep {
    let s = CGFloat(px)
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0
    )!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)

    let razerGreen = NSColor(calibratedRed: 0.25, green: 0.90, blue: 0.20, alpha: 1.0)
    let cyanGlow   = NSColor(calibratedRed: 0.08, green: 0.78, blue: 0.65, alpha: 1.0)

    drawBackdrop(s: s, accentPrimary: razerGreen, accentSecondary: cyanGlow)

    // Stereo soundwave arcs on left & right behind the speakers
    let waveCenter = NSPoint(x: s * 0.50, y: s * 0.53)
    for (idx, radiusMul) in [0.30, 0.365].enumerated() {
        let r = s * CGFloat(radiusMul)
        let alpha: CGFloat = (idx == 0) ? 0.55 : 0.25
        let lw = max(1.5, s * 0.020)

        let rightArc = NSBezierPath()
        rightArc.appendArc(withCenter: waveCenter, radius: r, startAngle: -26, endAngle: 26, clockwise: false)
        rightArc.lineCapStyle = .round
        rightArc.lineWidth = lw
        razerGreen.withAlphaComponent(alpha).setStroke()
        rightArc.stroke()

        let leftArc = NSBezierPath()
        leftArc.appendArc(withCenter: waveCenter, radius: r, startAngle: 154, endAngle: 206, clockwise: false)
        leftArc.lineCapStyle = .round
        leftArc.lineWidth = lw
        cyanGlow.withAlphaComponent(alpha).setStroke()
        leftArc.stroke()
    }

    // Main dual-speaker SF Symbol matching the menu bar icon
    drawSymbolGradient(
        symbolName: "hifispeaker.2.fill",
        pointSize: s * 0.42,
        weight: .medium,
        center: NSPoint(x: s * 0.50, y: s * 0.54),
        s: s,
        topColor: NSColor(calibratedWhite: 1.0, alpha: 1.0),
        bottomColor: NSColor(calibratedRed: 0.78, green: 0.85, blue: 0.82, alpha: 1.0)
    )

    // Signature 3-color mini LED equalizer bar at bottom
    let segCount = 9
    let totalW = s * 0.44
    let gap = s * 0.014
    let segW = (totalW - gap * CGFloat(segCount - 1)) / CGFloat(segCount)
    let segH = s * 0.036
    let startX = (s - totalW) / 2.0
    let y = s * 0.165

    let yellow = NSColor(calibratedRed: 1.0, green: 0.80, blue: 0.08, alpha: 1.0)
    let red    = NSColor(calibratedRed: 1.0, green: 0.26, blue: 0.22, alpha: 1.0)

    for i in 0..<segCount {
        let rx = startX + CGFloat(i) * (segW + gap)
        let r = NSRect(x: rx, y: y, width: segW, height: segH)
        let col: NSColor = (i < 6) ? razerGreen : (i < 8 ? yellow : red)
        NSGraphicsContext.saveGraphicsState()
        let g = NSShadow()
        g.shadowColor = col.withAlphaComponent(0.7)
        g.shadowBlurRadius = s * 0.018
        g.shadowOffset = .zero
        g.set()
        col.setFill()
        NSBezierPath(roundedRect: r, xRadius: segH * 0.45, yRadius: segH * 0.45).fill()
        NSGraphicsContext.restoreGraphicsState()
    }

    NSGraphicsContext.restoreGraphicsState()
    return rep
}

func resizeToPNG(_ master: NSBitmapImageRep, px: Int) -> Data {
    if px == master.pixelsWide {
        return master.representation(using: .png, properties: [:])!
    }
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0
    )!
    NSGraphicsContext.saveGraphicsState()
    let ctx = NSGraphicsContext(bitmapImageRep: rep)!
    ctx.imageInterpolation = .high
    NSGraphicsContext.current = ctx
    if let cgImg = master.cgImage {
        ctx.cgContext.interpolationQuality = .high
        ctx.cgContext.draw(cgImg, in: CGRect(x: 0, y: 0, width: px, height: px))
    }
    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

let masterRep = renderMaster(px: 1024)
var pngCache: [Int: Data] = [:]
var body = Data()
for entry in entries {
    let png = pngCache[entry.px] ?? {
        let d = resizeToPNG(masterRep, px: entry.px)
        pngCache[entry.px] = d
        return d
    }()
    let chunkSize = UInt32(8 + png.count).bigEndian
    body.append(contentsOf: entry.type.utf8)
    withUnsafeBytes(of: chunkSize) { body.append(contentsOf: $0) }
    body.append(png)
}

var icns = Data()
icns.append(contentsOf: "icns".utf8)
let totalSize = UInt32(8 + body.count).bigEndian
withUnsafeBytes(of: totalSize) { icns.append(contentsOf: $0) }
icns.append(body)
try! icns.write(to: URL(fileURLWithPath: outIcnsPath), options: .atomic)
