import Cocoa

let outIcnsPath = CommandLine.arguments[1]

let entries: [(type: String, px: Int)] = [
    ("icp4", 16), ("ic11", 32), ("icp5", 32), ("ic12", 64),
    ("ic07", 128), ("ic13", 256), ("ic08", 256), ("ic14", 512),
    ("ic09", 512), ("ic10", 1024),
]

func renderPNG(px: Int) -> Data {
    let s = CGFloat(px)
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0
    )!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)

    let inset = s * 0.08
    let bgRect = NSRect(x: inset, y: inset, width: s - inset * 2, height: s - inset * 2)
    let bgPath = NSBezierPath(roundedRect: bgRect, xRadius: s * 0.22, yRadius: s * 0.22)
    let grad = NSGradient(
        starting: NSColor(calibratedRed: 0.14, green: 0.16, blue: 0.15, alpha: 1.0),
        ending: NSColor(calibratedRed: 0.06, green: 0.07, blue: 0.07, alpha: 1.0)
    )!
    grad.draw(in: bgPath, angle: -90)

    let razerGreen = NSColor(calibratedRed: 0.27, green: 0.84, blue: 0.17, alpha: 1.0)
    razerGreen.withAlphaComponent(0.65).setStroke()
    bgPath.lineWidth = max(1.0, s * 0.025)
    bgPath.stroke()

    // Draw L/R speakers (Nommo) + Center bar (Leviathan)
    let lw = max(1.5, s * 0.038)
    razerGreen.setStroke()

    let leftSpk = NSBezierPath(ovalIn: NSRect(x: s * 0.19, y: s * 0.42, width: s * 0.24, height: s * 0.24))
    leftSpk.lineWidth = lw
    leftSpk.stroke()
    let leftDot = NSBezierPath(ovalIn: NSRect(x: s * 0.27, y: s * 0.50, width: s * 0.08, height: s * 0.08))
    razerGreen.setFill()
    leftDot.fill()

    let rightSpk = NSBezierPath(ovalIn: NSRect(x: s * 0.57, y: s * 0.42, width: s * 0.24, height: s * 0.24))
    rightSpk.lineWidth = lw
    rightSpk.stroke()
    let rightDot = NSBezierPath(ovalIn: NSRect(x: s * 0.65, y: s * 0.50, width: s * 0.08, height: s * 0.08))
    rightDot.fill()

    // Soundbar below (Leviathan)
    let barRect = NSRect(x: s * 0.22, y: s * 0.22, width: s * 0.56, height: s * 0.11)
    let barPath = NSBezierPath(roundedRect: barRect, xRadius: s * 0.055, yRadius: s * 0.055)
    barPath.lineWidth = lw
    barPath.stroke()

    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

var body = Data()
for entry in entries {
    let png = renderPNG(px: entry.px)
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
