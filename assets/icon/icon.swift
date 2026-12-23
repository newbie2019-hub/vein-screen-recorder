// Vein app icon — editable source. Draws the 1024×1024 master with CoreGraphics (needs macOS 13+).
//   swift icon.swift [out.png] [small]     (default out: icon-1024.png; any 2nd argument draws the 16/32px master)
// Rebuild everything (run in this folder):
//   swift icon.swift icon-1024.png && swift icon.swift /tmp/vein-small.png small
//   for s in 16 32 128 256 512; do for k in 1 2; do px=$((s*k)); [ $k = 2 ] && x=@2x || x=
//     [ $px -le 32 ] && src=/tmp/vein-small.png || src=icon-1024.png
//     sips -z $px $px $src --out Vein.iconset/icon_${s}x${s}$x.png; done; done
//   iconutil -c icns Vein.iconset
// Coordinates are in a 1024 canvas with y pointing UP (CoreGraphics default).
import AppKit
import SwiftUI  // only for the continuous-corner (squircle) path

let out = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "icon-1024.png"
let small = CommandLine.arguments.count > 2   // any 2nd argument: heavier V, no capillaries — the master for the 16 and 32px sizes

let sRGB = CGColorSpace(name: CGColorSpace.sRGB)!
let ctx = CGContext(data: nil, width: 1024, height: 1024, bitsPerComponent: 8, bytesPerRow: 0,
                    space: sRGB, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
typealias P = CGPoint

// ── Drawing helpers ─────────────────────────────────────────────────────
func c(_ hex: UInt32, _ a: CGFloat = 1) -> CGColor {
    CGColor(colorSpace: sRGB, components: [CGFloat((hex >> 16) & 0xFF) / 255, CGFloat((hex >> 8) & 0xFF) / 255, CGFloat(hex & 0xFF) / 255, a])!
}
func mix(_ a: UInt32, _ b: UInt32, _ t: CGFloat) -> CGColor {
    func ch(_ s: UInt32) -> CGFloat { let x = CGFloat((a >> s) & 0xFF), y = CGFloat((b >> s) & 0xFF); return (x + (y - x) * t) / 255 }
    return CGColor(colorSpace: sRGB, components: [ch(16), ch(8), ch(0), 1])!
}
func grad(_ stops: [(CGFloat, CGColor)]) -> CGGradient {
    CGGradient(colorsSpace: sRGB, colors: stops.map { $0.1 } as CFArray, locations: stops.map { $0.0 })!
}
/// Vertical gradient; stop 0 is at y0, stop 1 at y1.
func linear(_ stops: [(CGFloat, CGColor)], fromY y0: CGFloat, toY y1: CGFloat) {
    ctx.drawLinearGradient(grad(stops), start: P(x: 0, y: y0), end: P(x: 0, y: y1), options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
}
/// Soft blob fading from `color` to transparent (eased, so it has no visible edge).
func glow(_ color: CGColor, at p: P, rx: CGFloat, ry: CGFloat) {
    ctx.saveGState(); ctx.translateBy(x: p.x, y: p.y); ctx.scaleBy(x: rx, y: ry)
    let a = color.alpha
    let stops: [(CGFloat, CGColor)] = [(0, color), (0.35, color.copy(alpha: a * 0.60)!), (0.70, color.copy(alpha: a * 0.16)!), (1, color.copy(alpha: 0)!)]
    ctx.drawRadialGradient(grad(stops), startCenter: .zero, startRadius: 0, endCenter: .zero, endRadius: 1, options: [])
    ctx.restoreGState()
}
func clipped(_ path: CGPath, _ body: () -> Void) { ctx.saveGState(); ctx.addPath(path); ctx.clip(); body(); ctx.restoreGState() }
func fill(_ path: CGPath, _ color: CGColor) { ctx.addPath(path); ctx.setFillColor(color); ctx.fillPath() }
/// Fill `path` with a shadow (or, with no offset, a glow) around it.
func shadowed(_ path: CGPath, dy: CGFloat, blur: CGFloat, color: CGColor, fill: CGColor) {
    ctx.saveGState(); ctx.setShadow(offset: CGSize(width: 0, height: dy), blur: blur, color: color)
    ctx.addPath(path); ctx.setFillColor(fill); ctx.fillPath(); ctx.restoreGState()
}
/// Soft shade/light along the inside edge of `path`, pushed inward in the (dx, dy) direction.
func innerShadow(_ path: CGPath, dx: CGFloat, dy: CGFloat, blur: CGFloat, color: CGColor) {
    clipped(path) {
        ctx.setShadow(offset: CGSize(width: dx, height: dy), blur: blur, color: color)
        ctx.addRect(CGRect(x: -500, y: -500, width: 2024, height: 2024)); ctx.addPath(path)
        ctx.setFillColor(c(0x000000)); ctx.fillPath(using: .evenOdd)
    }
}
func circle(_ p: P, _ r: CGFloat) -> CGPath { CGPath(ellipseIn: CGRect(x: p.x - r, y: p.y - r, width: 2 * r, height: 2 * r), transform: nil) }

// ── Vessels: cubic centrelines whose width tapers from w0 to w1 ─────────
/// `root` > 0 makes the vessel swell out of a fine point over that fraction of its length.
struct Seg { var p0, c1, c2, p3: P; var w0, w1: CGFloat; var root: CGFloat = 0 }

/// Point and tangent on the centreline at t.
func at(_ s: Seg, _ t: CGFloat) -> (P, P) {
    let u = 1 - t
    let p = P(x: u*u*u*s.p0.x + 3*u*u*t*s.c1.x + 3*u*t*t*s.c2.x + t*t*t*s.p3.x,
              y: u*u*u*s.p0.y + 3*u*u*t*s.c1.y + 3*u*t*t*s.c2.y + t*t*t*s.p3.y)
    let d = P(x: 3*u*u*(s.c1.x - s.p0.x) + 6*u*t*(s.c2.x - s.c1.x) + 3*t*t*(s.p3.x - s.c2.x),
              y: 3*u*u*(s.c1.y - s.p0.y) + 6*u*t*(s.c2.y - s.c1.y) + 3*t*t*(s.p3.y - s.c2.y))
    return (p, d)
}
func width(_ s: Seg, _ t: CGFloat) -> CGFloat {
    let u = s.root > 0 ? min(1, t / s.root) : 1
    return (s.w0 + (s.w1 - s.w0) * t) * (0.04 + 0.96 * (1 - (1 - u) * (1 - u)))
}
/// A smaller vessel leaving `parent` at t — tangent to it, the way real vessels fork — and curving to `end`.
/// `bend` pushes the far half sideways (fraction of its length) for an S-curve.
func branch(_ parent: Seg, _ t: CGFloat, to end: P, _ w0: CGFloat, _ w1: CGFloat, bend: CGFloat = 0) -> Seg {
    let (p, d) = at(parent, t)
    let len = hypot(end.x - p.x, end.y - p.y), dl = hypot(d.x, d.y)
    let c1 = P(x: p.x + d.x / dl * len * 0.45, y: p.y + d.y / dl * len * 0.45)
    let c2 = P(x: c1.x + (end.x - c1.x) * 0.6 - (end.y - p.y) * bend, y: c1.y + (end.y - c1.y) * 0.6 + (end.x - p.x) * bend)
    return Seg(p0: p, c1: c1, c2: c2, p3: end, w0: w0, w1: w1)
}
/// Outline of the vessels; `k` scales their width (k < 1 gives the blood running inside).
func shape(_ segs: [Seg], _ k: CGFloat = 1) -> CGPath {
    func outline(_ s: Seg) -> CGPath {
        var l: [P] = [], r: [P] = []
        for i in 0...48 {
            let t = CGFloat(i) / 48
            let (p, d) = at(s, t)
            let n = hypot(d.x, d.y), w = width(s, t) * k / 2
            l.append(P(x: p.x - d.y / n * w, y: p.y + d.x / n * w)); r.append(P(x: p.x + d.y / n * w, y: p.y - d.x / n * w))
        }
        let body = CGMutablePath(); body.addLines(between: l + r.reversed()); body.closeSubpath()
        return body.union(circle(s.p0, width(s, 0) * k / 2)).union(circle(s.p3, s.w1 * k / 2))
    }
    return segs.dropFirst().reduce(outline(segs[0])) { $0.union(outline($1)) }
}

// ── Tile: 824pt squircle on the 1024 canvas (standard macOS margins) ────
let tile = Path(roundedRect: CGRect(x: 100, y: 100, width: 824, height: 824), cornerRadius: 185.4, style: .continuous).cgPath

shadowed(tile, dy: -12, blur: 26, color: c(0x000000, 0.38), fill: c(0x8E0014))
clipped(tile) {
    linear([(0, c(0x4A0008)), (0.5, c(0x98001A)), (1, c(0xC30420))], fromY: 100, toY: 924)
    glow(c(0xE0102A, 0.60), at: P(x: 512, y: 930), rx: 640, ry: 420)   // hot light falling from the top
    // rim light: bright along the top edge, faint at the bottom so the tile keeps its edge on dark backgrounds
    clipped(tile.copy(strokingWithWidth: 8, lineCap: .butt, lineJoin: .round, miterLimit: 10)) {
        linear([(0, c(0xFFFFFF, 0.10)), (0.6, c(0xFF9AAA, 0.12)), (1, c(0xFF9AAA, 0.55))], fromY: 100, toY: 924)
    }
}

// ── The V: two vessels swelling out of one point, plus capillaries ──────
let vertex = P(x: 512, y: 246)
let left  = Seg(p0: vertex, c1: P(x: 474, y: 420), c2: P(x: 354, y: 580), p3: P(x: 282, y: 772), w0: small ? 210 : 168, w1: small ? 130 : 44, root: 0.24)
let right = Seg(p0: vertex, c1: P(x: 552, y: 430), c2: P(x: 666, y: 590), p3: P(x: 746, y: 754), w0: small ? 200 : 146, w1: small ? 120 : 36, root: 0.24)
let arms = [left, right]
let twig = branch(left, 0.50, to: P(x: 188, y: 640), 32, 6, bend: 0.12)
let capillaries = small ? [] : [twig,
                   branch(twig, 0.45, to: P(x: 198, y: 518), 15, 4, bend: -0.10),
                   branch(right, 0.42, to: P(x: 838, y: 600), 28, 6, bend: -0.12),
                   branch(right, 0.60, to: P(x: 628, y: 762), 22, 5, bend: 0.16)]
let vein = shape(arms + capillaries)

// Heat from the junction lighting the tile from underneath.
clipped(tile) { glow(c(0xFF2A48, 0.45), at: P(x: 512, y: 350), rx: 230, ry: 230) }

// The vein itself: dark, sunk just under the surface of the tile.
clipped(vein) { linear([(0, c(0x1C0003)), (1, c(0x4A0009))], fromY: 230, toY: 800) }
innerShadow(vein, dx: 0, dy: -14, blur: 22, color: c(0x000000, 0.85))   // shade under the upper lip
innerShadow(vein, dx: 0, dy: 5, blur: 6, color: c(0xFF6A80, 0.45))      // light catching the lower lip

// Blood: red-hot in the capillaries…
if !small { shadowed(shape(capillaries, 0.42), dy: 0, blur: 16, color: c(0xFF1F3D, 0.90), fill: c(0xFF3D58)) }
// …white-hot in the V, hottest where the two vessels meet.
let blood = shape(arms, 0.52)
shadowed(blood, dy: 0, blur: 30, color: c(0xFF1F3D, 0.95), fill: c(0xFF2443))
for i in 0...10 { let t = CGFloat(i) / 10; fill(shape(arms, 0.52 - 0.34 * t), mix(0xFF2443, 0xFFF3F5, t)) }
clipped(blood) { glow(c(0xFFFFFF, 0.95), at: P(x: 512, y: 380), rx: 220, ry: 220) }

let rep = NSBitmapImageRep(cgImage: ctx.makeImage()!)
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: out))
