import AppKit

@MainActor
final class AssistShareCard {
    let view = NSView()
    var onPrimary: (() -> Void)? {
        get { primaryButton.onClick }
        set { primaryButton.onClick = newValue }
    }
    var onSecondary: (() -> Void)? {
        get { secondaryButton.onClick }
        set { secondaryButton.onClick = newValue }
    }

    let titleLabel = HubTheme.makeLabel("", size: 15, weight: .semibold)
    let primaryButton = ModernButton(variant: .primary)
    let secondaryButton = ModernButton(variant: .secondary)

    init() {
        view.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let row = HubTheme.makeStack(
            [titleLabel, HubTheme.makeSpacer(minWidth: 12, priority: .init(1)), secondaryButton, primaryButton],
            orientation: .horizontal, alignment: .centerY, spacing: 8
        )
        view.addSubview(row)
        row.pinEdges(to: view)
        row.heightAnchor.constraint(equalToConstant: 40).isActive = true
    }

    func update(_ state: AssistService.State, copied: Bool, lang: AppLanguage) {
        var title: String
        var primary: String?
        var secondary: String?
        switch state {
        case .idle, .offline, .failed:
            title = (state == .offline ? AssistText.offline : state == .failed ? .failed : .title).string
            primary = AssistText.getCode.string
        case .connecting, .starting:
            title = (state == .connecting ? AssistText.connecting : .starting).string
            secondary = AssistText.cancel.string
        case .code(let code):
            title = code.prefix(3) + " " + code.dropFirst(3)
            primary = copied ? lang.t("share.copied") : AssistText.copy.string
            secondary = AssistText.cancel.string
        case .active:
            title = AssistText.active.string
            secondary = AssistText.end.string
        }
        if case .code = state {
            titleLabel.font = .monospacedDigitSystemFont(ofSize: 28, weight: .semibold)
            titleLabel.isSelectable = true
        } else {
            titleLabel.font = .systemFont(ofSize: 15, weight: .semibold)
            titleLabel.isSelectable = false
        }
        titleLabel.stringValue = title
        titleLabel.textColor = state == .offline || state == .failed ? .systemOrange : .labelColor
        primaryButton.isHidden = primary == nil
        if let primary {
            primaryButton.variant = copied ? .success : .primary
            primaryButton.configure(title: primary, leadingSymbol: copied ? "checkmark" : nil)
        }
        secondaryButton.isHidden = secondary == nil
        if let secondary { secondaryButton.configure(title: secondary) }
    }
}
