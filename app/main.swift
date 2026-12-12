import Cocoa

private let kLaunchAgentLabel = "com.local.razerstage"
private let kPrefMode = "rs_mode"
private let kPrefNommoGain = "rs_nommo_gain"
private let kPrefLeviGain = "rs_levi_gain"
private let kPrefDelayMs = "rs_delay_ms"

// Bridge C callback to Swift singleton
private weak var gSharedDelegate: AppDelegate?
private func routerStateChangedCallback() {
    gSharedDelegate?.handleRouterStateChanged()
}

final class LEDLevelMeterView: NSView {
    private let segmentCount = 24
    private var litSegments: Int = 0
    private var peakSegment: Int = -1
    private var peakHoldTicks: Int = 0

    func update(linearPeak: Float) {
        let newLit: Int
        if linearPeak <= 0.0004 {
            newLit = 0
        } else {
            // Logarithmic dB mapping: -48 dB -> 0 segments, -1 dB -> 24 segments
            let db = 20.0 * log10(Double(linearPeak))
            let normalized = max(0.0, min(1.0, (db + 48.0) / 47.0))
            newLit = Int(round(normalized * Double(segmentCount)))
        }

        if newLit >= peakSegment && newLit > 0 {
            peakSegment = newLit - 1
            peakHoldTicks = 10 // ~0.4s hold at 25fps
        } else if peakHoldTicks > 0 {
            peakHoldTicks -= 1
        } else if peakSegment >= 0 {
            peakSegment -= 1
        }

        if newLit != litSegments || peakSegment >= 0 {
            litSegments = newLit
            needsDisplay = true
        }
    }

    override var intrinsicContentSize: NSSize {
        NSSize(width: 308, height: 7)
    }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        let gap: CGFloat = 2.5
        let totalGaps = gap * CGFloat(segmentCount - 1)
        let segW = (bounds.width - totalGaps) / CGFloat(segmentCount)
        let segH = bounds.height

        let green  = NSColor(calibratedRed: 0.27, green: 0.84, blue: 0.17, alpha: 1.0) // Razer green
        let yellow = NSColor(calibratedRed: 1.00, green: 0.80, blue: 0.05, alpha: 1.0)
        let red    = NSColor(calibratedRed: 1.00, green: 0.24, blue: 0.20, alpha: 1.0)
        let offCol = NSColor.labelColor.withAlphaComponent(0.11)

        for i in 0..<segmentCount {
            let x = CGFloat(i) * (segW + gap)
            let rect = NSRect(x: x, y: 0, width: segW, height: segH)
            let path = NSBezierPath(roundedRect: rect, xRadius: 1.8, yRadius: 1.8)

            let activeColor: NSColor
            if i < 16 {
                activeColor = green
            } else if i < 21 {
                activeColor = yellow
            } else {
                activeColor = red
            }

            if i < litSegments {
                activeColor.setFill()
            } else if i == peakSegment && peakSegment >= 0 {
                activeColor.withAlphaComponent(0.85).setFill()
            } else {
                offCol.setFill()
            }
            path.fill()
        }
    }
}

final class StagePopoverController: NSViewController {
    private let statusBadge = NSTextField(labelWithString: "")
    private let nommoDot = NSTextField(labelWithString: "")
    private let leviDot = NSTextField(labelWithString: "")

    private let masterPercentLabel = NSTextField(labelWithString: "45%")
    private let muteButton = NSButton()
    private let masterSlider = NSSlider(value: 45, minValue: 0, maxValue: 100, target: nil, action: nil)

    private let modeControl = NSSegmentedControl(
        labels: ["3.1 影院", "音乐同步", "仅天狼星", "仅利维坦"],
        trackingMode: .selectOne,
        target: nil,
        action: nil
    )
    private let modeDescLabel = NSTextField(labelWithString: "")

    private let nommoValLabel = NSTextField(labelWithString: "100%")
    private let nommoSlider = NSSlider(value: 100, minValue: 0, maxValue: 150, target: nil, action: nil)
    private let nommoMeter = LEDLevelMeterView()

    private let leviValLabel = NSTextField(labelWithString: "100%")
    private let leviSlider = NSSlider(value: 100, minValue: 0, maxValue: 150, target: nil, action: nil)
    private let leviMeter = LEDLevelMeterView()

    private let delayValLabel = NSTextField(labelWithString: "0 ms")
    private let delaySlider = NSSlider(value: 0, minValue: -60, maxValue: 60, target: nil, action: nil)
    private let delayResetBtn = NSButton(title: "归零", target: nil, action: nil)

    private let testButton = NSButton(title: "测试左 / 中 / 右声道", target: nil, action: nil)
    private let setDefaultButton = NSButton(title: "设为默认输出", target: nil, action: nil)
    private let loginCheckbox = NSButton(checkboxWithTitle: "开机自启", target: nil, action: nil)
    private let quitButton = NSButton(title: "退出", target: nil, action: nil)

    var onToggleLaunchAtLogin: (() -> Void)?
    var isLaunchAtLoginEnabled: (() -> Bool)?
    var onQuit: (() -> Void)?

    private var meterTimer: Timer?

    override func loadView() {
        let root = NSView(frame: NSRect(x: 0, y: 0, width: 340, height: 425))
        self.view = root

        let stack = NSStackView()
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 10
        stack.translatesAutoresizingMaskIntoConstraints = false
        root.addSubview(stack)

        NSLayoutConstraint.activate([
            stack.topAnchor.constraint(equalTo: root.topAnchor, constant: 14),
            stack.leadingAnchor.constraint(equalTo: root.leadingAnchor, constant: 16),
            stack.trailingAnchor.constraint(equalTo: root.trailingAnchor, constant: -16),
            stack.bottomAnchor.constraint(lessThanOrEqualTo: root.bottomAnchor, constant: -14),
        ])

        // 1. Header
        let headerRow = NSStackView()
        headerRow.orientation = .horizontal
        headerRow.alignment = .centerY
        let titleLabel = NSTextField(labelWithString: "Razer 双音响影院")
        titleLabel.font = .systemFont(ofSize: 14, weight: .semibold)
        statusBadge.font = .systemFont(ofSize: 11, weight: .medium)
        statusBadge.alignment = .right
        headerRow.addArrangedSubview(titleLabel)
        headerRow.addArrangedSubview(NSView())
        headerRow.addArrangedSubview(statusBadge)
        headerRow.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(headerRow)

        // 2. Device connection indicators
        let devRow = NSStackView()
        devRow.orientation = .horizontal
        devRow.spacing = 14
        nommoDot.font = .systemFont(ofSize: 11)
        leviDot.font = .systemFont(ofSize: 11)
        devRow.addArrangedSubview(nommoDot)
        devRow.addArrangedSubview(leviDot)
        stack.addArrangedSubview(devRow)

        stack.addArrangedSubview(makeSeparator())

        // 3. Master Volume
        let masterHeader = makeLabelRow(left: "总音量（同步 Mac 音量键）", rightField: masterPercentLabel)
        stack.addArrangedSubview(masterHeader)

        let masterRow = NSStackView()
        masterRow.orientation = .horizontal
        masterRow.spacing = 8
        masterRow.alignment = .centerY
        muteButton.bezelStyle = .inline
        muteButton.isBordered = false
        muteButton.target = self
        muteButton.action = #selector(toggleMute)
        muteButton.widthAnchor.constraint(equalToConstant: 24).isActive = true

        masterSlider.isContinuous = true
        masterSlider.target = self
        masterSlider.action = #selector(masterSliderChanged)
        masterSlider.widthAnchor.constraint(equalToConstant: 276).isActive = true

        masterRow.addArrangedSubview(muteButton)
        masterRow.addArrangedSubview(masterSlider)
        stack.addArrangedSubview(masterRow)

        stack.addArrangedSubview(makeSeparator())

        // 4. Mode Picker
        let modeTitle = NSTextField(labelWithString: "声场模式")
        modeTitle.font = .systemFont(ofSize: 11.5, weight: .medium)
        modeTitle.textColor = .secondaryLabelColor
        stack.addArrangedSubview(modeTitle)

        modeControl.segmentStyle = .rounded
        modeControl.controlSize = .regular
        modeControl.target = self
        modeControl.action = #selector(modeChanged)
        modeControl.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(modeControl)

        modeDescLabel.font = .systemFont(ofSize: 10.5)
        modeDescLabel.textColor = .secondaryLabelColor
        modeDescLabel.lineBreakMode = .byWordWrapping
        modeDescLabel.maximumNumberOfLines = 2
        modeDescLabel.preferredMaxLayoutWidth = 308
        stack.addArrangedSubview(modeDescLabel)

        stack.addArrangedSubview(makeSeparator())

        // 5. Independent Speaker Balance
        stack.addArrangedSubview(makeLabelRow(left: "天狼星 2.1（左右 + 低音炮）", rightField: nommoValLabel))
        nommoSlider.isContinuous = true
        nommoSlider.target = self
        nommoSlider.action = #selector(nommoSliderChanged)
        nommoSlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(nommoSlider)
        configureMeter(nommoMeter)
        stack.addArrangedSubview(nommoMeter)

        stack.addArrangedSubview(makeLabelRow(left: "利维坦巨兽（屏幕正中）", rightField: leviValLabel))
        leviSlider.isContinuous = true
        leviSlider.target = self
        leviSlider.action = #selector(leviSliderChanged)
        leviSlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(leviSlider)
        configureMeter(leviMeter)
        stack.addArrangedSubview(leviMeter)

        stack.addArrangedSubview(makeSeparator())

        // 6. Delay Alignment
        let delayHeader = NSStackView()
        delayHeader.orientation = .horizontal
        delayHeader.alignment = .centerY
        let delayTitle = NSTextField(labelWithString: "声像延迟对齐")
        delayTitle.font = .systemFont(ofSize: 11.5, weight: .medium)
        delayValLabel.font = .monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        delayValLabel.textColor = .secondaryLabelColor
        delayResetBtn.bezelStyle = .rounded
        delayResetBtn.controlSize = .mini
        delayResetBtn.target = self
        delayResetBtn.action = #selector(resetDelay)
        delayHeader.addArrangedSubview(delayTitle)
        delayHeader.addArrangedSubview(NSView())
        delayHeader.addArrangedSubview(delayValLabel)
        delayHeader.addArrangedSubview(delayResetBtn)
        delayHeader.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(delayHeader)

        delaySlider.isContinuous = true
        delaySlider.target = self
        delaySlider.action = #selector(delaySliderChanged)
        delaySlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(delaySlider)

        let delayHint = NSTextField(labelWithString: "负值延迟利维坦 · 正值延迟天狼星（消除双音响回声感）")
        delayHint.font = .systemFont(ofSize: 10)
        delayHint.textColor = .tertiaryLabelColor
        stack.addArrangedSubview(delayHint)

        stack.addArrangedSubview(makeSeparator())

        // 7. Action Buttons
        let actionRow = NSStackView()
        actionRow.orientation = .horizontal
        actionRow.spacing = 8
        testButton.bezelStyle = .rounded
        testButton.controlSize = .small
        testButton.target = self
        testButton.action = #selector(playTestTone)

        setDefaultButton.bezelStyle = .rounded
        setDefaultButton.controlSize = .small
        setDefaultButton.target = self
        setDefaultButton.action = #selector(setAsDefault)

        actionRow.addArrangedSubview(testButton)
        actionRow.addArrangedSubview(NSView())
        actionRow.addArrangedSubview(setDefaultButton)
        actionRow.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(actionRow)

        // 8. Footer
        let footerRow = NSStackView()
        footerRow.orientation = .horizontal
        footerRow.alignment = .centerY
        loginCheckbox.controlSize = .small
        loginCheckbox.target = self
        loginCheckbox.action = #selector(toggleLogin)

        quitButton.bezelStyle = .rounded
        quitButton.controlSize = .small
        quitButton.target = self
        quitButton.action = #selector(quitClicked)

        footerRow.addArrangedSubview(loginCheckbox)
        footerRow.addArrangedSubview(NSView())
        footerRow.addArrangedSubview(quitButton)
        footerRow.widthAnchor.constraint(equalToConstant: 308).isActive = true
        stack.addArrangedSubview(footerRow)
    }

    override func viewWillAppear() {
        super.viewWillAppear()
        refreshUI()
        meterTimer?.invalidate()
        meterTimer = Timer.scheduledTimer(withTimeInterval: 0.04, repeats: true) { [weak self] _ in
            self?.updateMetersOnly()
        }
    }

    override func viewWillDisappear() {
        super.viewWillDisappear()
        meterTimer?.invalidate()
        meterTimer = nil
    }

    private func makeSeparator() -> NSBox {
        let box = NSBox()
        box.boxType = .separator
        box.widthAnchor.constraint(equalToConstant: 308).isActive = true
        return box
    }

    private func makeLabelRow(left: String, rightField: NSTextField) -> NSStackView {
        let row = NSStackView()
        row.orientation = .horizontal
        let lbl = NSTextField(labelWithString: left)
        lbl.font = .systemFont(ofSize: 11.5, weight: .medium)
        rightField.font = .monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        rightField.textColor = .secondaryLabelColor
        row.addArrangedSubview(lbl)
        row.addArrangedSubview(NSView())
        row.addArrangedSubview(rightField)
        row.widthAnchor.constraint(equalToConstant: 308).isActive = true
        return row
    }

    private func configureMeter(_ m: LEDLevelMeterView) {
        m.translatesAutoresizingMaskIntoConstraints = false
        m.widthAnchor.constraint(equalToConstant: 308).isActive = true
        m.heightAnchor.constraint(equalToConstant: 7).isActive = true
    }

    private func updateMetersOnly() {
        let st = router_get_state()
        nommoMeter.update(linearPeak: st.peak_nommo)
        leviMeter.update(linearPeak: st.peak_leviathan)
    }

    func refreshUI() {
        let st = router_get_state()

        if !st.driver_present {
            statusBadge.stringValue = "未安装虚拟驱动"
            statusBadge.textColor = .systemRed
        } else if !st.driver_is_default {
            statusBadge.stringValue = "未设为默认输出"
            statusBadge.textColor = .systemOrange
        } else if st.running {
            statusBadge.stringValue = st.surround_active ? "运行中 · 5.1 环绕源" : "运行中"
            statusBadge.textColor = .systemGreen
        } else {
            statusBadge.stringValue = "等待音响接入"
            statusBadge.textColor = .secondaryLabelColor
        }

        nommoDot.stringValue = st.nommo_connected ? "● 天狼星 2.1（USB）" : "○ 天狼星未连接"
        nommoDot.textColor = st.nommo_connected ? .systemGreen : .tertiaryLabelColor

        leviDot.stringValue = st.leviathan_connected ? "● 利维坦（3.5mm）" : "○ 利维坦未连接"
        leviDot.textColor = st.leviathan_connected ? .systemGreen : .tertiaryLabelColor

        let volPct = Int(round(st.master_volume * 100.0))
        masterSlider.doubleValue = Double(volPct)
        masterPercentLabel.stringValue = st.master_muted ? "已静音" : "\(volPct)%"
        let muteIcon = st.master_muted || volPct == 0 ? "speaker.slash.fill" : "speaker.wave.2.fill"
        muteButton.image = NSImage(systemSymbolName: muteIcon, accessibilityDescription: "Mute")

        modeControl.selectedSegment = Int(st.mode.rawValue)
        switch st.mode {
        case RS_MODE_CINEMA_31:
            modeDescLabel.stringValue = "中置人声 → 屏幕下方利维坦 · 左右宽声场 + 低音 → 天狼星 2.1（自动兼容 5.1 与 2.0）"
        case RS_MODE_MUSIC_SYNC:
            modeDescLabel.stringValue = "两台音响同步输出完整立体声，按各自增益比例自由混合"
        case RS_MODE_NOMMO_ONLY:
            modeDescLabel.stringValue = "仅由天狼星专业版 2.1 发声，利维坦静音"
        case RS_MODE_LEVI_ONLY:
            modeDescLabel.stringValue = "仅由屏幕下方利维坦巨兽发声，天狼星静音"
        default:
            modeDescLabel.stringValue = ""
        }

        let nPct = Int(round(st.nommo_gain * 100.0))
        nommoSlider.doubleValue = Double(nPct)
        nommoValLabel.stringValue = "\(nPct)%"

        let lPct = Int(round(st.leviathan_gain * 100.0))
        leviSlider.doubleValue = Double(lPct)
        leviValLabel.stringValue = "\(lPct)%"

        let dMs = Int(round(st.delay_ms))
        delaySlider.doubleValue = Double(dMs)
        delayValLabel.stringValue = dMs == 0 ? "0 ms" : (dMs > 0 ? "+\(dMs) ms" : "\(dMs) ms")

        setDefaultButton.isHidden = !st.driver_present || st.driver_is_default
        loginCheckbox.state = (isLaunchAtLoginEnabled?() ?? false) ? .on : .off
    }

    // MARK: - Actions
    @objc private func toggleMute() {
        let st = router_get_state()
        router_set_master_mute(!st.master_muted)
        refreshUI()
    }

    @objc private func masterSliderChanged() {
        let scalar = Float(masterSlider.doubleValue / 100.0)
        if scalar > 0.01 && router_get_state().master_muted {
            router_set_master_mute(false)
        }
        router_set_master_volume(scalar)
        refreshUI()
    }

    @objc private func modeChanged() {
        let idx = modeControl.selectedSegment
        let mode = rs_mode_t(rawValue: UInt32(idx))
        router_set_mode(mode)
        UserDefaults.standard.set(idx, forKey: kPrefMode)
        refreshUI()
    }

    @objc private func nommoSliderChanged() {
        let gain = Float(nommoSlider.doubleValue / 100.0)
        router_set_nommo_gain(gain)
        UserDefaults.standard.set(gain, forKey: kPrefNommoGain)
        nommoValLabel.stringValue = "\(Int(round(nommoSlider.doubleValue)))%"
    }

    @objc private func leviSliderChanged() {
        let gain = Float(leviSlider.doubleValue / 100.0)
        router_set_leviathan_gain(gain)
        UserDefaults.standard.set(gain, forKey: kPrefLeviGain)
        leviValLabel.stringValue = "\(Int(round(leviSlider.doubleValue)))%"
    }

    @objc private func delaySliderChanged() {
        let ms = Float(round(delaySlider.doubleValue))
        router_set_delay_ms(ms)
        UserDefaults.standard.set(ms, forKey: kPrefDelayMs)
        let dMs = Int(ms)
        delayValLabel.stringValue = dMs == 0 ? "0 ms" : (dMs > 0 ? "+\(dMs) ms" : "\(dMs) ms")
    }

    @objc private func resetDelay() {
        router_set_delay_ms(0.0)
        UserDefaults.standard.set(Float(0.0), forKey: kPrefDelayMs)
        refreshUI()
    }

    @objc private func playTestTone() {
        router_play_test_tone()
    }

    @objc private func setAsDefault() {
        _ = router_set_as_default_output()
        refreshUI()
    }

    @objc private func toggleLogin() {
        onToggleLaunchAtLogin?()
        refreshUI()
    }

    @objc private func quitClicked() {
        onQuit?()
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    private var statusItem: NSStatusItem!
    private let popover = NSPopover()
    private let popoverVC = StagePopoverController()
    private var eventMonitor: Any?

    private var launchAgentURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/LaunchAgents/\(kLaunchAgentLabel).plist")
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        if let bundleID = Bundle.main.bundleIdentifier {
            let running = NSRunningApplication.runningApplications(withBundleIdentifier: bundleID)
            if running.count > 1 {
                NSApp.terminate(nil)
                return
            }
        }

        gSharedDelegate = self

        // Restore persisted user preferences before starting audio
        let ud = UserDefaults.standard
        if ud.object(forKey: kPrefMode) != nil {
            router_set_mode(rs_mode_t(rawValue: UInt32(ud.integer(forKey: kPrefMode))))
        }
        if ud.object(forKey: kPrefNommoGain) != nil {
            router_set_nommo_gain(ud.float(forKey: kPrefNommoGain))
        }
        if ud.object(forKey: kPrefLeviGain) != nil {
            router_set_leviathan_gain(ud.float(forKey: kPrefLeviGain))
        }
        if ud.object(forKey: kPrefDelayMs) != nil {
            router_set_delay_ms(ud.float(forKey: kPrefDelayMs))
        }

        _ = router_init(routerStateChangedCallback)

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.target = self
            btn.action = #selector(togglePopover)
        }

        popover.contentViewController = popoverVC
        popover.behavior = .transient
        popover.animates = true

        popoverVC.isLaunchAtLoginEnabled = { [weak self] in
            self?.isLaunchAtLoginEnabled() ?? false
        }
        popoverVC.onToggleLaunchAtLogin = { [weak self] in
            self?.toggleLaunchAtLogin()
        }
        popoverVC.onQuit = {
            NSApp.terminate(nil)
        }

        updateStatusButton()

        NSWorkspace.shared.notificationCenter.addObserver(
            self,
            selector: #selector(handleWake),
            name: NSWorkspace.didWakeNotification,
            object: nil
        )
    }

    func applicationWillTerminate(_ notification: Notification) {
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        router_shutdown(true)
    }

    @objc private func handleWake() {
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) {
            router_refresh_devices()
        }
    }

    func handleRouterStateChanged() {
        updateStatusButton()
        if popover.isShown {
            popoverVC.refreshUI()
        }
    }

    private func updateStatusButton() {
        guard let button = statusItem.button else { return }
        let st = router_get_state()

        let iconName: String
        if !st.driver_present || !st.running {
            iconName = "hifispeaker.2"
        } else if st.master_muted || st.master_volume <= 0.005 {
            iconName = "speaker.slash.fill"
        } else {
            iconName = "hifispeaker.2.fill"
        }

        if let img = NSImage(systemSymbolName: iconName, accessibilityDescription: "RazerStage") {
            let cfg = NSImage.SymbolConfiguration(pointSize: 13.5, weight: .medium)
            let configured = img.withSymbolConfiguration(cfg) ?? img
            configured.isTemplate = true
            button.image = configured
            button.imagePosition = .imageLeading
        }

        let title: String
        if !st.driver_present {
            title = " !"
        } else if st.master_muted {
            title = " 静音"
        } else {
            title = " \(Int(round(st.master_volume * 100.0)))%"
        }
        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
        ]
        button.attributedTitle = NSAttributedString(string: title, attributes: attrs)
    }

    @objc private func togglePopover() {
        guard let button = statusItem.button else { return }
        if popover.isShown {
            popover.performClose(nil)
        } else {
            popoverVC.refreshUI()
            NSApp.activate(ignoringOtherApps: true)
            popover.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        }
    }

    private func isLaunchAtLoginEnabled() -> Bool {
        FileManager.default.fileExists(atPath: launchAgentURL.path)
    }

    private func toggleLaunchAtLogin() {
        if isLaunchAtLoginEnabled() {
            try? FileManager.default.removeItem(at: launchAgentURL)
        } else {
            guard let execPath = Bundle.main.executablePath else { return }
            let dir = launchAgentURL.deletingLastPathComponent()
            try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let plist: [String: Any] = [
                "Label": kLaunchAgentLabel,
                "ProgramArguments": [execPath],
                "RunAtLoad": true,
                "KeepAlive": false,
                "ProcessType": "Interactive",
            ]
            if let data = try? PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0) {
                try? data.write(to: launchAgentURL, options: .atomic)
            }
        }
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
