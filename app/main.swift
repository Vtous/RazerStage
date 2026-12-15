import Cocoa

private let kLaunchAgentLabel = "com.local.razerstage"
private let kPrefMode = "rs_mode"
private let kPrefNommoGain = "rs_nommo_gain"
private let kPrefLeviGain = "rs_levi_gain"
private let kPrefDelayMs = "rs_delay_ms"
private let kPrefAlertBuiltin = "rs_alert_builtin"
private let kPrefNightSchedule = "rs_night_schedule_enabled"
private let kPrefDaytimeMode = "rs_daytime_mode"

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
            let db = 20.0 * log10(Double(linearPeak))
            let normalized = max(0.0, min(1.0, (db + 48.0) / 47.0))
            newLit = Int(round(normalized * Double(segmentCount)))
        }

        if newLit >= peakSegment && newLit > 0 {
            peakSegment = newLit - 1
            peakHoldTicks = 10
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

        let green  = NSColor(calibratedRed: 0.27, green: 0.84, blue: 0.17, alpha: 1.0)
        let yellow = NSColor(calibratedRed: 1.00, green: 0.80, blue: 0.05, alpha: 1.0)
        let red    = NSColor(calibratedRed: 1.00, green: 0.24, blue: 0.20, alpha: 1.0)
        let offCol = NSColor.labelColor.withAlphaComponent(0.11)

        for i in 0..<segmentCount {
            let x = CGFloat(i) * (segW + gap)
            let rect = NSRect(x: x, y: 0, width: segW, height: segH)
            let path = NSBezierPath(roundedRect: rect, xRadius: 1.8, yRadius: 1.8)

            let activeColor: NSColor
            if i < 16 { activeColor = green }
            else if i < 21 { activeColor = yellow }
            else { activeColor = red }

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

final class AppVolumeRowView: NSView {
    let bundleID: String
    private let iconView = NSImageView()
    private let nameLabel = NSTextField(labelWithString: "")
    private let muteBtn = NSButton()
    private let slider = NSSlider(value: 100, minValue: 0, maxValue: 100, target: nil, action: nil)
    private let pctLabel = NSTextField(labelWithString: "100%")

    var onVolumeChange: ((String, Float) -> Void)?
    var onToggleMute: ((String) -> Void)?

    init(entry: AudioAppEntry) {
        self.bundleID = entry.bundleID
        super.init(frame: NSRect(x: 0, y: 0, width: 308, height: 24))
        translatesAutoresizingMaskIntoConstraints = false
        widthAnchor.constraint(equalToConstant: 308).isActive = true
        heightAnchor.constraint(equalToConstant: 24).isActive = true

        let row = NSStackView()
        row.orientation = .horizontal
        row.alignment = .centerY
        row.spacing = 6
        row.translatesAutoresizingMaskIntoConstraints = false
        addSubview(row)
        NSLayoutConstraint.activate([
            row.topAnchor.constraint(equalTo: topAnchor),
            row.bottomAnchor.constraint(equalTo: bottomAnchor),
            row.leadingAnchor.constraint(equalTo: leadingAnchor),
            row.trailingAnchor.constraint(equalTo: trailingAnchor),
        ])

        iconView.imageScaling = .scaleProportionallyUpOrDown
        iconView.widthAnchor.constraint(equalToConstant: 16).isActive = true
        iconView.heightAnchor.constraint(equalToConstant: 16).isActive = true

        nameLabel.font = .systemFont(ofSize: 11)
        nameLabel.lineBreakMode = .byTruncatingTail
        nameLabel.widthAnchor.constraint(equalToConstant: 96).isActive = true

        muteBtn.bezelStyle = .inline
        muteBtn.isBordered = false
        muteBtn.target = self
        muteBtn.action = #selector(muteClicked)
        muteBtn.widthAnchor.constraint(equalToConstant: 18).isActive = true

        slider.isContinuous = true
        slider.controlSize = .small
        slider.target = self
        slider.action = #selector(sliderChanged)
        slider.widthAnchor.constraint(equalToConstant: 122).isActive = true

        pctLabel.font = .monospacedDigitSystemFont(ofSize: 10.5, weight: .medium)
        pctLabel.textColor = .secondaryLabelColor
        pctLabel.alignment = .right
        pctLabel.widthAnchor.constraint(equalToConstant: 34).isActive = true

        row.addArrangedSubview(iconView)
        row.addArrangedSubview(nameLabel)
        row.addArrangedSubview(muteBtn)
        row.addArrangedSubview(slider)
        row.addArrangedSubview(pctLabel)

        update(entry: entry)
    }

    required init?(coder: NSCoder) { fatalError() }

    func update(entry: AudioAppEntry) {
        iconView.image = entry.icon
        nameLabel.stringValue = entry.isPlaying ? "\(entry.name) ♪" : entry.name
        let pct = Int(round(entry.volume * 100.0))
        slider.doubleValue = Double(pct)
        pctLabel.stringValue = entry.muted ? "静音" : "\(pct)%"
        let sym = (entry.muted || pct == 0) ? "speaker.slash.fill" : "speaker.wave.2.fill"
        muteBtn.image = NSImage(systemSymbolName: sym, accessibilityDescription: "Mute")
    }

    @objc private func sliderChanged() {
        let pct = Int(round(slider.doubleValue))
        pctLabel.stringValue = "\(pct)%"
        let sym = pct == 0 ? "speaker.slash.fill" : "speaker.wave.2.fill"
        muteBtn.image = NSImage(systemSymbolName: sym, accessibilityDescription: "Mute")
        onVolumeChange?(bundleID, Float(pct) / 100.0)
    }

    @objc private func muteClicked() {
        onToggleMute?(bundleID)
    }
}

final class StagePopoverController: NSViewController {
    private let rootStack = NSStackView()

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
    private let nightScheduleCheckbox = NSButton(checkboxWithTitle: "夜间自动仅利维坦（22:00–07:00，省电）", target: nil, action: nil)

    private let nommoValLabel = NSTextField(labelWithString: "100%")
    private let nommoSlider = NSSlider(value: 100, minValue: 0, maxValue: 150, target: nil, action: nil)
    private let nommoMeter = LEDLevelMeterView()

    private let leviValLabel = NSTextField(labelWithString: "100%")
    private let leviSlider = NSSlider(value: 100, minValue: 0, maxValue: 150, target: nil, action: nil)
    private let leviMeter = LEDLevelMeterView()

    // System Alert Sound section
    private let alertPctLabel = NSTextField(labelWithString: "40%")
    private let alertTestBtn = NSButton(title: "试听", target: nil, action: nil)
    private let alertSlider = NSSlider(value: 40, minValue: 0, maxValue: 100, target: nil, action: nil)
    private let alertBuiltinCheckbox = NSButton(checkboxWithTitle: "提示音改走 Mac mini 机箱小喇叭", target: nil, action: nil)

    // Per-App Volume section
    private let appsContainer = NSStackView()
    private var appRowsByBundle: [String: AppVolumeRowView] = [:]

    // Delay Alignment
    private let delayValLabel = NSTextField(labelWithString: "0 ms")
    private let delaySlider = NSSlider(value: 0, minValue: -60, maxValue: 60, target: nil, action: nil)
    private let delayResetBtn = NSButton(title: "归零", target: nil, action: nil)

    private let testButton = NSButton(title: "测试左 / 中 / 右声道", target: nil, action: nil)
    private let setDefaultButton = NSButton(title: "设为默认输出", target: nil, action: nil)
    private let loginCheckbox = NSButton(checkboxWithTitle: "开机自启", target: nil, action: nil)
    private let quitButton = NSButton(title: "退出", target: nil, action: nil)

    var appMixer: PerAppAudioMixer?
    var onToggleLaunchAtLogin: (() -> Void)?
    var isLaunchAtLoginEnabled: (() -> Bool)?
    var isNightScheduleEnabled: (() -> Bool)?
    var isNightHoursNow: (() -> Bool)?
    var onToggleNightSchedule: ((Bool) -> Void)?
    var onManualModeChanged: ((rs_mode_t) -> Void)?
    var onQuit: (() -> Void)?

    private var meterTimer: Timer?

    override func loadView() {
        let root = NSView(frame: NSRect(x: 0, y: 0, width: 340, height: 560))
        self.view = root

        rootStack.orientation = .vertical
        rootStack.alignment = .leading
        rootStack.spacing = 9
        rootStack.translatesAutoresizingMaskIntoConstraints = false
        root.addSubview(rootStack)

        NSLayoutConstraint.activate([
            rootStack.topAnchor.constraint(equalTo: root.topAnchor, constant: 13),
            rootStack.leadingAnchor.constraint(equalTo: root.leadingAnchor, constant: 16),
            rootStack.trailingAnchor.constraint(equalTo: root.trailingAnchor, constant: -16),
            rootStack.bottomAnchor.constraint(equalTo: root.bottomAnchor, constant: -13),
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
        rootStack.addArrangedSubview(headerRow)

        // 2. Device status dots
        let devRow = NSStackView()
        devRow.orientation = .horizontal
        devRow.spacing = 14
        nommoDot.font = .systemFont(ofSize: 11)
        leviDot.font = .systemFont(ofSize: 11)
        devRow.addArrangedSubview(nommoDot)
        devRow.addArrangedSubview(leviDot)
        rootStack.addArrangedSubview(devRow)

        rootStack.addArrangedSubview(makeSeparator())

        // 3. Master Volume
        rootStack.addArrangedSubview(makeLabelRow(left: "总音量（同步 Mac 音量键）", rightField: masterPercentLabel))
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
        rootStack.addArrangedSubview(masterRow)

        rootStack.addArrangedSubview(makeSeparator())

        // 4. Soundstage Mode
        modeControl.segmentStyle = .rounded
        modeControl.controlSize = .regular
        modeControl.target = self
        modeControl.action = #selector(modeChanged)
        modeControl.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(modeControl)

        modeDescLabel.font = .systemFont(ofSize: 10.5)
        modeDescLabel.textColor = .secondaryLabelColor
        modeDescLabel.lineBreakMode = .byWordWrapping
        modeDescLabel.maximumNumberOfLines = 2
        modeDescLabel.preferredMaxLayoutWidth = 308
        rootStack.addArrangedSubview(modeDescLabel)

        nightScheduleCheckbox.controlSize = .small
        nightScheduleCheckbox.target = self
        nightScheduleCheckbox.action = #selector(toggleNightSchedule)
        rootStack.addArrangedSubview(nightScheduleCheckbox)

        rootStack.addArrangedSubview(makeSeparator())

        // 5. Dual-Speaker Gains + 24-segment LED Meters
        rootStack.addArrangedSubview(makeLabelRow(left: "天狼星 2.1（左右 + 低音炮）", rightField: nommoValLabel))
        nommoSlider.isContinuous = true
        nommoSlider.target = self
        nommoSlider.action = #selector(nommoSliderChanged)
        nommoSlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(nommoSlider)
        configureMeter(nommoMeter)
        rootStack.addArrangedSubview(nommoMeter)

        rootStack.addArrangedSubview(makeLabelRow(left: "利维坦巨兽（屏幕正中）", rightField: leviValLabel))
        leviSlider.isContinuous = true
        leviSlider.target = self
        leviSlider.action = #selector(leviSliderChanged)
        leviSlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(leviSlider)
        configureMeter(leviMeter)
        rootStack.addArrangedSubview(leviMeter)

        rootStack.addArrangedSubview(makeSeparator())

        // 6. System Alert Sound Control
        let alertHeader = NSStackView()
        alertHeader.orientation = .horizontal
        alertHeader.alignment = .centerY
        let alertTitle = NSTextField(labelWithString: "系统提醒音")
        alertTitle.font = .systemFont(ofSize: 11.5, weight: .medium)
        alertPctLabel.font = .monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        alertPctLabel.textColor = .secondaryLabelColor
        alertTestBtn.bezelStyle = .rounded
        alertTestBtn.controlSize = .mini
        alertTestBtn.target = self
        alertTestBtn.action = #selector(testAlertSound)
        alertHeader.addArrangedSubview(alertTitle)
        alertHeader.addArrangedSubview(NSView())
        alertHeader.addArrangedSubview(alertPctLabel)
        alertHeader.addArrangedSubview(alertTestBtn)
        alertHeader.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(alertHeader)

        alertSlider.isContinuous = true
        alertSlider.controlSize = .small
        alertSlider.target = self
        alertSlider.action = #selector(alertSliderChanged)
        alertSlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(alertSlider)

        alertBuiltinCheckbox.controlSize = .small
        alertBuiltinCheckbox.target = self
        alertBuiltinCheckbox.action = #selector(toggleAlertBuiltin)
        rootStack.addArrangedSubview(alertBuiltinCheckbox)

        rootStack.addArrangedSubview(makeSeparator())

        // 7. Per-App Volume Mixer
        let appHeader = NSStackView()
        appHeader.orientation = .horizontal
        appHeader.alignment = .centerY
        let appTitle = NSTextField(labelWithString: "应用独立音量")
        appTitle.font = .systemFont(ofSize: 11.5, weight: .medium)
        let appHint = NSTextField(labelWithString: "<100% 启用独立控制")
        appHint.font = .systemFont(ofSize: 10)
        appHint.textColor = .tertiaryLabelColor
        appHeader.addArrangedSubview(appTitle)
        appHeader.addArrangedSubview(NSView())
        appHeader.addArrangedSubview(appHint)
        appHeader.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(appHeader)

        appsContainer.orientation = .vertical
        appsContainer.alignment = .leading
        appsContainer.spacing = 4
        rootStack.addArrangedSubview(appsContainer)

        rootStack.addArrangedSubview(makeSeparator())

        // 8. Delay Alignment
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
        rootStack.addArrangedSubview(delayHeader)

        delaySlider.isContinuous = true
        delaySlider.controlSize = .small
        delaySlider.target = self
        delaySlider.action = #selector(delaySliderChanged)
        delaySlider.widthAnchor.constraint(equalToConstant: 308).isActive = true
        rootStack.addArrangedSubview(delaySlider)

        rootStack.addArrangedSubview(makeSeparator())

        // 9. Action Buttons + Footer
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
        rootStack.addArrangedSubview(actionRow)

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
        rootStack.addArrangedSubview(footerRow)
    }

    override func viewWillAppear() {
        super.viewWillAppear()
        refreshUI(rebuildApps: true)
        meterTimer?.invalidate()
        meterTimer = Timer.scheduledTimer(withTimeInterval: 0.04, repeats: true) { [weak self] _ in
            self?.updateMetersOnly()
        }
    }

    override func viewWillDisappear() {
        super.viewWillDisappear()
        meterTimer?.invalidate()
        meterTimer = nil
        // Release row views & app icon bitmaps while popover is closed to minimize RAM footprint
        for v in appsContainer.arrangedSubviews {
            appsContainer.removeArrangedSubview(v)
            v.removeFromSuperview()
        }
        appRowsByBundle.removeAll()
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

    func rebuildAppRows() {
        guard let mixer = appMixer else { return }
        let entries = mixer.listAudioApps(includeIcons: true)

        for v in appsContainer.arrangedSubviews {
            appsContainer.removeArrangedSubview(v)
            v.removeFromSuperview()
        }
        appRowsByBundle.removeAll()

        if entries.isEmpty {
            let empty = NSTextField(labelWithString: "暂无正在运行的可调音应用")
            empty.font = .systemFont(ofSize: 11)
            empty.textColor = .tertiaryLabelColor
            appsContainer.addArrangedSubview(empty)
        } else {
            for entry in entries.prefix(6) {
                let row = AppVolumeRowView(entry: entry)
                row.onVolumeChange = { [weak self] bid, vol in
                    self?.appMixer?.setAppVolume(bundleID: bid, volume: vol)
                }
                row.onToggleMute = { [weak self] bid in
                    self?.appMixer?.toggleAppMute(bundleID: bid)
                    self?.rebuildAppRows()
                }
                appRowsByBundle[entry.bundleID] = row
                appsContainer.addArrangedSubview(row)
            }
        }
        view.layoutSubtreeIfNeeded()
    }

    func refreshUI(rebuildApps: Bool = false) {
        let st = router_get_state()

        let isNight = isNightHoursNow?() ?? false
        if !st.driver_present {
            statusBadge.stringValue = "未安装虚拟驱动"
            statusBadge.textColor = .systemRed
        } else if !st.driver_is_default {
            statusBadge.stringValue = "未设为默认输出"
            statusBadge.textColor = .systemOrange
        } else if st.running && st.sleeping {
            statusBadge.stringValue = isNight ? "夜间休眠中" : "休眠省电中"
            statusBadge.textColor = .systemTeal
        } else if st.running {
            if st.surround_active {
                statusBadge.stringValue = "运行中 · 5.1 环绕源"
            } else if st.mode == RS_MODE_LEVI_ONLY && isNight {
                statusBadge.stringValue = "夜间单路运行"
            } else {
                statusBadge.stringValue = "运行中"
            }
            statusBadge.textColor = .systemGreen
        } else {
            statusBadge.stringValue = "等待音响接入"
            statusBadge.textColor = .secondaryLabelColor
        }

        nommoDot.stringValue = st.nommo_connected ? "● 天狼星 2.1（USB）" : "○ 天狼星未连接"
        nommoDot.textColor = st.nommo_connected ? .systemGreen : .tertiaryLabelColor

        leviDot.stringValue = st.leviathan_connected ? "● 利维坦（3.5mm）" : "○ 利维坦未连接"
        leviDot.textColor = st.leviathan_connected ? .systemGreen : .tertiaryLabelColor

        let isDragging = (NSApp.currentEvent?.type == .leftMouseDragged)
        let volPct = Int(round(st.master_volume * 100.0))
        if !isDragging {
            masterSlider.doubleValue = Double(st.master_volume * 100.0)
        }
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
        if !isDragging { nommoSlider.doubleValue = Double(nPct) }
        nommoValLabel.stringValue = "\(nPct)%"

        let lPct = Int(round(st.leviathan_gain * 100.0))
        if !isDragging { leviSlider.doubleValue = Double(lPct) }
        leviValLabel.stringValue = "\(lPct)%"

        let alertPct = Int(round(router_get_system_alert_volume() * 100.0))
        if !isDragging { alertSlider.doubleValue = Double(alertPct) }
        alertPctLabel.stringValue = "\(alertPct)%"
        alertBuiltinCheckbox.state = st.alert_uses_builtin ? .on : .off
        alertBuiltinCheckbox.isEnabled = st.builtin_speaker_present

        let dMs = Int(round(st.delay_ms))
        if !isDragging { delaySlider.doubleValue = Double(dMs) }
        delayValLabel.stringValue = dMs == 0 ? "0 ms" : (dMs > 0 ? "+\(dMs) ms" : "\(dMs) ms")

        nightScheduleCheckbox.state = (isNightScheduleEnabled?() ?? true) ? .on : .off
        setDefaultButton.isHidden = !st.driver_present || st.driver_is_default
        loginCheckbox.state = (isLaunchAtLoginEnabled?() ?? false) ? .on : .off

        if rebuildApps {
            rebuildAppRows()
        }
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
        let volPct = Int(round(masterSlider.doubleValue))
        masterPercentLabel.stringValue = "\(volPct)%"
    }

    @objc private func modeChanged() {
        let idx = modeControl.selectedSegment
        let mode = rs_mode_t(rawValue: UInt32(idx))
        router_set_mode(mode)
        UserDefaults.standard.set(idx, forKey: kPrefMode)
        onManualModeChanged?(mode)
        refreshUI()
    }

    @objc private func toggleNightSchedule() {
        let enabled = (nightScheduleCheckbox.state == .on)
        onToggleNightSchedule?(enabled)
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

    @objc private func alertSliderChanged() {
        let scalar = Float(alertSlider.doubleValue / 100.0)
        router_set_system_alert_volume(scalar)
        alertPctLabel.stringValue = "\(Int(round(alertSlider.doubleValue)))%"
    }

    @objc private func testAlertSound() {
        NSSound.beep()
    }

    @objc private func toggleAlertBuiltin() {
        let useBuiltin = (alertBuiltinCheckbox.state == .on)
        UserDefaults.standard.set(useBuiltin, forKey: kPrefAlertBuiltin)
        router_set_alert_use_builtin_speaker(useBuiltin)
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

final class AppDelegate: NSObject, NSApplicationDelegate, NSPopoverDelegate {
    private var statusItem: NSStatusItem!
    private var popover: NSPopover?
    private var popoverVC: StagePopoverController?
    private let appMixer = PerAppAudioMixer()

    private var nightScheduleTimer: Timer?
    private var lastSchedulePeriod: String = ""
    private var manualOverridePeriod: String = ""
    private var lastStatusRenderKey: String = ""

    private var launchAgentURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/LaunchAgents/\(kLaunchAgentLabel).plist")
    }

    private func isNightScheduleEnabled() -> Bool {
        let ud = UserDefaults.standard
        if ud.object(forKey: kPrefNightSchedule) == nil {
            return true // Default ON: 22:00–07:00 Leviathan-only power-saving schedule
        }
        return ud.bool(forKey: kPrefNightSchedule)
    }

    private func isNightHoursNow() -> Bool {
        let hour = Calendar.current.component(.hour, from: Date())
        return hour >= 22 || hour < 7
    }

    private func currentPeriodKey() -> String {
        let cal = Calendar.current
        let now = Date()
        let comps = cal.dateComponents([.year, .month, .day, .hour], from: now)
        let hour = comps.hour ?? 12
        // Group 22:00..23:59 with the following 00:00..06:59 into one continuous night key
        let anchorDate: Date
        if hour < 7 {
            anchorDate = cal.date(byAdding: .day, value: -1, to: now) ?? now
        } else {
            anchorDate = now
        }
        let ac = cal.dateComponents([.year, .month, .day], from: anchorDate)
        let tag = (hour >= 22 || hour < 7) ? "night" : "day"
        return "\(ac.year ?? 0)-\(ac.month ?? 0)-\(ac.day ?? 0)-\(tag)"
    }

    private func applyNightSchedule(force: Bool = false) {
        guard isNightScheduleEnabled() else { return }
        let period = currentPeriodKey()
        if !force && period == lastSchedulePeriod { return }
        if !force && manualOverridePeriod == period { return }

        lastSchedulePeriod = period
        let ud = UserDefaults.standard

        if isNightHoursNow() {
            let curMode = router_get_state().mode
            if curMode != RS_MODE_LEVI_ONLY {
                ud.set(Int(curMode.rawValue), forKey: kPrefDaytimeMode)
            }
            router_set_mode(RS_MODE_LEVI_ONLY)
        } else {
            let savedDay = ud.object(forKey: kPrefDaytimeMode) != nil
                ? rs_mode_t(rawValue: UInt32(ud.integer(forKey: kPrefDaytimeMode)))
                : RS_MODE_CINEMA_31
            let targetMode = (savedDay == RS_MODE_LEVI_ONLY) ? RS_MODE_CINEMA_31 : savedDay
            router_set_mode(targetMode)
            ud.set(Int(targetMode.rawValue), forKey: kPrefMode)
        }
        handleRouterStateChanged()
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
        if ud.object(forKey: kPrefAlertBuiltin) != nil {
            router_set_alert_use_builtin_speaker(ud.bool(forKey: kPrefAlertBuiltin))
        }

        _ = router_init(routerStateChangedCallback)

        appMixer.onAppsChanged = { [weak self] in
            guard let self = self, self.popover?.isShown == true else { return }
            self.popoverVC?.rebuildAppRows()
        }
        appMixer.startMonitoring()

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.target = self
            btn.action = #selector(togglePopover)
        }

        // Apply 22:00–07:00 schedule at launch & check once per minute with generous timer coalescing
        applyNightSchedule(force: true)
        let sched = Timer.scheduledTimer(withTimeInterval: 60.0, repeats: true) { [weak self] _ in
            self?.applyNightSchedule(force: false)
        }
        sched.tolerance = 15.0
        nightScheduleTimer = sched

        updateStatusButton()

        NSWorkspace.shared.notificationCenter.addObserver(
            self,
            selector: #selector(handleWake),
            name: NSWorkspace.didWakeNotification,
            object: nil
        )
    }

    func applicationWillTerminate(_ notification: Notification) {
        nightScheduleTimer?.invalidate()
        nightScheduleTimer = nil
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        appMixer.stopAll()
        router_shutdown(true)
    }

    @objc private func handleWake() {
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak self] in
            router_refresh_devices()
            self?.applyNightSchedule(force: false)
            self?.appMixer.syncActiveTaps()
        }
    }

    func handleRouterStateChanged() {
        updateStatusButton()
        if popover?.isShown == true {
            popoverVC?.refreshUI()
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

        let title: String
        if !st.driver_present {
            title = " !"
        } else if st.master_muted {
            title = " 静音"
        } else {
            title = " \(Int(round(st.master_volume * 100.0)))%"
        }

        let renderKey = "\(iconName)|\(title)"
        if renderKey == lastStatusRenderKey { return }
        lastStatusRenderKey = renderKey

        if let img = NSImage(systemSymbolName: iconName, accessibilityDescription: "RazerStage") {
            let cfg = NSImage.SymbolConfiguration(pointSize: 13.5, weight: .medium)
            let configured = img.withSymbolConfiguration(cfg) ?? img
            configured.isTemplate = true
            button.image = configured
            button.imagePosition = .imageLeading
        }

        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
        ]
        button.attributedTitle = NSAttributedString(string: title, attributes: attrs)
    }

    @objc private func togglePopover() {
        guard let button = statusItem.button else { return }
        if let existing = popover, existing.isShown {
            existing.performClose(nil)
            return
        }

        // Lazily instantiate popover & view controller on demand; released on close to free glass backing store
        let vc = StagePopoverController()
        vc.appMixer = appMixer
        vc.isLaunchAtLoginEnabled = { [weak self] in
            self?.isLaunchAtLoginEnabled() ?? false
        }
        vc.onToggleLaunchAtLogin = { [weak self] in
            self?.toggleLaunchAtLogin()
        }
        vc.isNightScheduleEnabled = { [weak self] in
            self?.isNightScheduleEnabled() ?? true
        }
        vc.isNightHoursNow = { [weak self] in
            self?.isNightHoursNow() ?? false
        }
        vc.onToggleNightSchedule = { [weak self] enabled in
            UserDefaults.standard.set(enabled, forKey: kPrefNightSchedule)
            if enabled {
                self?.manualOverridePeriod = ""
                self?.applyNightSchedule(force: true)
            }
        }
        vc.onManualModeChanged = { [weak self] mode in
            guard let self = self else { return }
            self.manualOverridePeriod = self.currentPeriodKey()
            if mode != RS_MODE_LEVI_ONLY {
                UserDefaults.standard.set(Int(mode.rawValue), forKey: kPrefDaytimeMode)
            }
        }
        vc.onQuit = {
            NSApp.terminate(nil)
        }

        let pop = NSPopover()
        pop.delegate = self
        pop.contentViewController = vc
        pop.behavior = .transient
        pop.animates = true

        self.popoverVC = vc
        self.popover = pop

        _ = vc.view
        vc.refreshUI(rebuildApps: true)
        NSApp.activate(ignoringOtherApps: true)
        pop.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
    }

    func popoverDidClose(_ notification: Notification) {
        popover?.contentViewController = nil
        popover = nil
        popoverVC = nil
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
