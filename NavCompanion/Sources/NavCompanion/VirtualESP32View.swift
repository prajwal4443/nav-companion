import SwiftUI

/// Simulated ESP32 TFT. It executes `ESP32Renderer`'s draw list, the same commands the firmware will draw,
/// at the firmware's 10 fps, from the simulated board's own state (never from the phone's route).
struct VirtualESP32View: View {
    let device: SimulatedESP32
    let profile: DisplayProfile
    /// Points per display pixel: ~0.75 for the thumbnail card, ~1.8 for the full preview.
    var onScreenScale: CGFloat = 1.8

    var body: some View {
        // A fixed start date: `.now` here would restart the schedule on every re-render and make frames uneven.
        TimelineView(.periodic(from: .distantPast, by: 1 / Double(ESP32Core.framesPerSecond))) { timeline in
            let drawCommands = ESP32Renderer.buildDrawList(core: device.core, now: timeline.date, profile: profile)
            Canvas { context, size in
                let pixelScale = size.width / CGFloat(profile.width)
                context.scaleBy(x: pixelScale, y: pixelScale)
                for command in drawCommands {
                    Self.executeCommand(command, in: &context)
                }
            }
        }
        .frame(width: CGFloat(profile.width) * onScreenScale, height: CGFloat(profile.height) * onScreenScale)
        .padding(10 * onScreenScale)
        .background(RoundedRectangle(cornerRadius: 14 * onScreenScale).fill(Color(white: 0.1)))
        .overlay(RoundedRectangle(cornerRadius: 14 * onScreenScale).stroke(Color(white: 0.3), lineWidth: 2))
    }

    private static func executeCommand(_ command: DrawCommand, in context: inout GraphicsContext) {
        switch command {
        case .fillRect(let x, let y, let width, let height, let color, let cornerRadius):
            let rect = CGRect(x: x, y: y, width: width, height: height)
            context.fill(Path(roundedRect: rect, cornerRadius: CGFloat(cornerRadius)), with: .color(convertToColor(color)))
        case .fillPolygon(let points, let color):
            context.fill(buildPath(points, isClosed: true), with: .color(convertToColor(color)))
        case .polyline(let points, let width, let color):
            context.stroke(buildPath(points, isClosed: false), with: .color(convertToColor(color)),
                           style: StrokeStyle(lineWidth: CGFloat(width), lineCap: .round, lineJoin: .round))
        case .fillCircle(let center, let radius, let color):
            let rect = CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2)
            context.fill(Path(ellipseIn: rect), with: .color(convertToColor(color)))
        case .text(let text, let origin, let size, let color, let angleDegrees):
            var textContext = context
            textContext.translateBy(x: CGFloat(origin.x), y: CGFloat(origin.y))
            textContext.rotate(by: .degrees(Double(angleDegrees)))
            textContext.draw(
                Text(text).font(.system(size: CGFloat(size), weight: .semibold)).foregroundColor(convertToColor(color)),
                at: .zero, anchor: .center
            )
        case .turnIcon(let turn, let origin, let size):
            var icon = context.resolve(Image(systemName: turn.symbolName))
            icon.shading = .color(.white)
            context.draw(icon, in: CGRect(x: origin.x, y: origin.y, width: size, height: size))
        }
    }

    private static func buildPath(_ points: [PixelPoint], isClosed: Bool) -> Path {
        var path = Path()
        for (index, point) in points.enumerated() {
            let location = CGPoint(x: point.x, y: point.y)
            if index == 0 { path.move(to: location) } else { path.addLine(to: location) }
        }
        if isClosed { path.closeSubpath() }
        return path
    }

    /// RGB565 → SwiftUI colour.
    private static func convertToColor(_ rgb565: UInt16) -> Color {
        Color(
            red: Double((rgb565 >> 11) & 0x1F) / 31,
            green: Double((rgb565 >> 5) & 0x3F) / 63,
            blue: Double(rgb565 & 0x1F) / 31
        )
    }
}

extension TurnCode {
    /// SF Symbol for the turn arrow (phone banner, and the stand-in for the firmware's icon bitmaps).
    var symbolName: String {
        switch self {
        case .straight: "arrow.up"
        case .left: "arrow.turn.up.left"
        case .right: "arrow.turn.up.right"
        case .slightLeft: "arrow.up.left"
        case .slightRight: "arrow.up.right"
        case .uTurn: "arrow.uturn.down"
        case .finish: "flag.checkered"
        }
    }
}
