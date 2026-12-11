import SwiftUI

// Standard system look: native lists, navigation and controls. Liquid Glass on iOS 26 / macOS 26 and later,
// materials and bordered buttons before that.

extension View {
    /// A floating panel (the device picker): glass, or thin material before iOS 26.
    @ViewBuilder func glassPanel(cornerRadius: CGFloat = 28) -> some View {
        if #available(iOS 26, macOS 26, *) {
            glassEffect(.regular, in: .rect(cornerRadius: cornerRadius))
        } else {
            background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: cornerRadius, style: .continuous))
        }
    }

    /// The main action of a screen (Power On, Download iOS).
    @ViewBuilder func primaryAction() -> some View {
        if #available(iOS 26, macOS 26, *) {
            buttonStyle(.glassProminent).controlSize(.large)
        } else {
            buttonStyle(.borderedProminent).controlSize(.large)
        }
    }

    /// Secondary actions (Show iPhone).
    @ViewBuilder func secondaryAction() -> some View {
        if #available(iOS 26, macOS 26, *) {
            buttonStyle(.glass).controlSize(.large)
        } else {
            buttonStyle(.bordered).controlSize(.large)
        }
    }

    /// Round icon buttons (the corner menu, the picker's Options / Install / Settings).
    /// circleAction's style without forcing the circle (the caller sets the border shape).
    @ViewBuilder func glassAction() -> some View {
        if #available(iOS 26, macOS 26, *) { buttonStyle(.glass) } else { buttonStyle(.bordered) }
    }

    @ViewBuilder func circleAction() -> some View {
        if #available(iOS 26, macOS 26, *) {
            buttonStyle(.glass).buttonBorderShape(.circle)
        } else if #available(iOS 17, macOS 14, *) {
            buttonStyle(.bordered).buttonBorderShape(.circle)
        } else {
            buttonStyle(.bordered).buttonBorderShape(.capsule)   // iOS 16: no .circle
        }
    }
}

extension Color {
    init(hex: UInt32) {
        self.init(red: Double((hex >> 16) & 0xff) / 255, green: Double((hex >> 8) & 0xff) / 255, blue: Double(hex & 0xff) / 255)
    }
}
