import Cocoa
import CoreAudio

struct AudioAppEntry {
    let bundleID: String
    let name: String
    let icon: NSImage?
    let processObjectIDs: [AudioObjectID]
    let isPlaying: Bool
    var volume: Float // 0.0 .. 1.0
    var muted: Bool
    var tapActive: Bool
}

@available(macOS 14.2, *)
private final class ActiveAppTap {
    let bundleID: String
    let slot: Int32
    var processObjectIDs: [AudioObjectID]
    var tapID: AudioObjectID = kAudioObjectUnknown
    var aggID: AudioObjectID = kAudioObjectUnknown
    var ioProcID: AudioDeviceIOProcID?

    private let lock = NSLock()
    private var targetGain: Float
    private var smoothGain: Float
    private var resamplePhase: Double = 0.0
    private var scratch = [Float](repeating: 0, count: 8192)

    init(bundleID: String, slot: Int32, processObjectIDs: [AudioObjectID], initialGain: Float) {
        self.bundleID = bundleID
        self.slot = slot
        self.processObjectIDs = processObjectIDs
        self.targetGain = initialGain
        self.smoothGain = initialGain
    }

    func setGain(_ gain: Float) {
        lock.lock()
        targetGain = gain
        lock.unlock()
    }

    func start() -> Bool {
        guard !processObjectIDs.isEmpty else { return false }

        // Tap raw 6ch stream of RazerStage directly (isMixdown = false) to avoid macOS 6ch->2ch downmix attenuation!
        let desc = CATapDescription()
        desc.processes = processObjectIDs
        desc.deviceUID = "com.local.razerstage.device"
        desc.stream = 0
        desc.isMixdown = false
        desc.isMono = false
        desc.isExclusive = false
        desc.uuid = UUID()
        desc.isPrivate = true
        desc.muteBehavior = .mutedWhenTapped

        var newTapID: AudioObjectID = kAudioObjectUnknown
        let tapStatus = AudioHardwareCreateProcessTap(desc, &newTapID)
        guard tapStatus == noErr, newTapID != kAudioObjectUnknown else {
            return false
        }
        self.tapID = newTapID

        // Query tap format (sample rate & channels)
        var fmtAddr = AudioObjectPropertyAddress(
            mSelector: kAudioTapPropertyFormat,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var asbd = AudioStreamBasicDescription()
        var fmtSize = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        _ = AudioObjectGetPropertyData(newTapID, &fmtAddr, 0, nil, &fmtSize, &asbd)
        let srcSR = (asbd.mSampleRate > 8000.0) ? asbd.mSampleRate : 48000.0

        let tapConfig: [String: Any] = [
            kAudioSubTapUIDKey as String: desc.uuid.uuidString,
            kAudioSubTapDriftCompensationKey as String: true
        ]
        let aggProps: [String: Any] = [
            kAudioAggregateDeviceNameKey: "RazerStageTap-\(bundleID)",
            kAudioAggregateDeviceUIDKey: "com.local.razerstage.tap.\(UUID().uuidString)",
            kAudioAggregateDeviceTapListKey: [tapConfig],
            kAudioAggregateDeviceTapAutoStartKey: true,
            kAudioAggregateDeviceIsPrivateKey: true
        ]

        var newAggID: AudioObjectID = kAudioObjectUnknown
        let aggStatus = AudioHardwareCreateAggregateDevice(aggProps as CFDictionary, &newAggID)
        guard aggStatus == noErr, newAggID != kAudioObjectUnknown else {
            AudioHardwareDestroyProcessTap(newTapID)
            self.tapID = kAudioObjectUnknown
            return false
        }
        self.aggID = newAggID

        var procID: AudioDeviceIOProcID?
        let queue = DispatchQueue.global(qos: .userInteractive)
        let ioBlock: AudioDeviceIOBlock = { [weak self] _, inInputData, _, _, _ in
            self?.handleTapInput(inInputData, srcSR: srcSR)
        }
        let procStatus = AudioDeviceCreateIOProcIDWithBlock(&procID, newAggID, queue, ioBlock)

        guard procStatus == noErr, let validProc = procID else {
            stop()
            return false
        }
        self.ioProcID = validProc

        let startStatus = AudioDeviceStart(newAggID, validProc)
        if startStatus != noErr {
            stop()
            return false
        }
        return true
    }

    private func handleTapInput(_ inInputData: UnsafePointer<AudioBufferList>, srcSR: Double) {
        let abl = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: inInputData))
        guard let firstBuf = abl.first, let rawPtr = firstBuf.mData, firstBuf.mNumberChannels > 0 else { return }

        let isNonInterleaved = (abl.count >= 2 && firstBuf.mNumberChannels == 1)
        let ch = isNonInterleaved ? abl.count : Int(firstBuf.mNumberChannels)
        let inFrames = Int(firstBuf.mDataByteSize) / (MemoryLayout<Float>.size * Int(firstBuf.mNumberChannels))
        guard inFrames > 0 else { return }

        lock.lock()
        let tGain = targetGain
        lock.unlock()

        let alpha: Float = 0.0025
        let ptr0 = rawPtr.assumingMemoryBound(to: Float.self)
        let needed = inFrames * 6
        if scratch.count < needed {
            scratch = [Float](repeating: 0, count: needed)
        }

        if abs(srcSR - 48000.0) < 1.0 {
            for i in 0..<inFrames {
                smoothGain += (tGain - smoothGain) * alpha
                let base = i * 6
                if isNonInterleaved {
                    for c in 0..<6 {
                        if c < abl.count, let p = abl[c].mData?.assumingMemoryBound(to: Float.self) {
                            scratch[base + c] = p[i] * smoothGain
                        } else if c == 1, abl.count == 1 {
                            scratch[base + 1] = ptr0[i] * smoothGain
                        } else {
                            scratch[base + c] = 0.0
                        }
                    }
                } else {
                    for c in 0..<6 {
                        if c < ch {
                            scratch[base + c] = ptr0[i * ch + c] * smoothGain
                        } else if c == 1 && ch == 1 {
                            scratch[base + 1] = ptr0[i] * smoothGain
                        } else {
                            scratch[base + c] = 0.0
                        }
                    }
                }
            }
            scratch.withUnsafeBufferPointer { bp in
                if let base = bp.baseAddress {
                    router_tap_push_6ch(slot, base, UInt32(inFrames))
                }
            }
        } else {
            let ratio = srcSR / 48000.0
            var outCount = 0
            var pos = resamplePhase
            while pos < Double(inFrames - 1) && outCount < 2048 {
                let i0 = Int(pos)
                let frac = Float(pos - Double(i0))
                smoothGain += (tGain - smoothGain) * alpha
                let base = outCount * 6
                for c in 0..<6 {
                    var s0: Float = 0.0
                    var s1: Float = 0.0
                    if isNonInterleaved {
                        if c < abl.count, let p = abl[c].mData?.assumingMemoryBound(to: Float.self) {
                            s0 = p[i0]; s1 = p[i0 + 1]
                        }
                    } else if c < ch {
                        s0 = ptr0[i0 * ch + c]; s1 = ptr0[(i0 + 1) * ch + c]
                    }
                    scratch[base + c] = (s0 + frac * (s1 - s0)) * smoothGain
                }
                outCount += 1
                pos += ratio
            }
            resamplePhase = pos - Double(inFrames)
            if resamplePhase < 0 { resamplePhase = 0 }
            if outCount > 0 {
                scratch.withUnsafeBufferPointer { bp in
                    if let base = bp.baseAddress {
                        router_tap_push_6ch(slot, base, UInt32(outCount))
                    }
                }
            }
        }
    }

    func stop() {
        if aggID != kAudioObjectUnknown, let proc = ioProcID {
            AudioDeviceStop(aggID, proc)
            AudioDeviceDestroyIOProcID(aggID, proc)
            ioProcID = nil
        }
        if aggID != kAudioObjectUnknown {
            AudioHardwareDestroyAggregateDevice(aggID)
            aggID = kAudioObjectUnknown
        }
        if tapID != kAudioObjectUnknown {
            AudioHardwareDestroyProcessTap(tapID)
            tapID = kAudioObjectUnknown
        }
        router_tap_clear_slot(slot)
    }

    deinit {
        stop()
    }
}

final class PerAppAudioMixer {
    private let kPrefVolumes = "rs_app_volumes"
    private let kPrefMutes   = "rs_app_mutes"

    private let priorityBundleIDs: [String] = [
        "com.google.Chrome",
        "com.tencent.QQMusicMac",
        "ru.keepcoder.Telegram",
        "com.tdesktop.Telegram",
        "com.tencent.xinWeChat",
        "com.apple.Safari",
        "com.colliderli.iina",
        "org.videolan.vlc",
        "com.spotify.client",
        "com.netease.163music",
    ]

    private var savedVolumes: [String: Float] = [:]
    private var savedMutes: [String: Bool] = [:]
    private var activeTaps: [String: AnyObject] = [:] // [bundleID: ActiveAppTap]
    private var usedSlots = Set<Int32>()

    private var listenerBlock: AudioObjectPropertyListenerBlock?
    var onAppsChanged: (() -> Void)?

    init() {
        let ud = UserDefaults.standard
        if let v = ud.dictionary(forKey: kPrefVolumes) as? [String: Double] {
            for (k, val) in v { savedVolumes[k] = Float(val) }
        }
        if let m = ud.dictionary(forKey: kPrefMutes) as? [String: Bool] {
            savedMutes = m
        }
    }

    func startMonitoring() {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyProcessObjectList,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            DispatchQueue.main.async {
                self?.syncActiveTaps()
                self?.onAppsChanged?()
            }
        }
        listenerBlock = block
        AudioObjectAddPropertyListenerBlock(
            AudioObjectID(kAudioObjectSystemObject),
            &addr,
            DispatchQueue.main,
            block
        )
        syncActiveTaps()
    }

    func stopAll() {
        if let block = listenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyProcessObjectList,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            AudioObjectRemovePropertyListenerBlock(
                AudioObjectID(kAudioObjectSystemObject),
                &addr,
                DispatchQueue.main,
                block
            )
            listenerBlock = nil
        }
        if #available(macOS 14.2, *) {
            for (_, obj) in activeTaps {
                (obj as? ActiveAppTap)?.stop()
            }
        }
        activeTaps.removeAll()
        usedSlots.removeAll()
    }

    func listAudioApps() -> [AudioAppEntry] {
        let runningGUIApps = NSWorkspace.shared.runningApplications.filter {
            $0.activationPolicy == .regular && $0.bundleIdentifier != Bundle.main.bundleIdentifier
        }
        var guiByBundle: [String: NSRunningApplication] = [:]
        for a in runningGUIApps {
            if let bid = a.bundleIdentifier {
                guiByBundle[bid] = a
            }
        }

        // Scan CoreAudio process objects
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyProcessObjectList,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var sz: UInt32 = 0
        AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &sz)
        let count = Int(sz) / MemoryLayout<AudioObjectID>.size
        var procIDs = [AudioObjectID](repeating: 0, count: count)
        if count > 0 {
            AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &sz, &procIDs)
        }

        var groupedObjIDs: [String: [AudioObjectID]] = [:]
        var playingBundles = Set<String>()

        for objID in procIDs {
            let pid = getUInt32Prop(objID, kAudioProcessPropertyPID).map { Int32(bitPattern: $0) } ?? -1
            let rawBundle = getStringProp(objID, kAudioProcessPropertyBundleID) ?? ""
            let runningOut = (getUInt32Prop(objID, kAudioProcessPropertyIsRunningOutput) ?? 0) != 0
            let procAppName = NSRunningApplication(processIdentifier: pid)?.localizedName ?? ""

            if rawBundle == Bundle.main.bundleIdentifier { continue }

            // Map helper processes back to their parent GUI app bundleID
            var parentBundle: String? = nil
            if !rawBundle.isEmpty {
                if guiByBundle[rawBundle] != nil {
                    parentBundle = rawBundle
                } else {
                    // e.g. com.google.Chrome.helper -> com.google.Chrome
                    for candidate in guiByBundle.keys {
                        if rawBundle.hasPrefix(candidate + ".") {
                            parentBundle = candidate
                            break
                        }
                    }
                }
            }
            // Fallback for WebKit GPU helpers (e.g. "QQ音乐 Graphics and Media")
            if parentBundle == nil && !procAppName.isEmpty {
                for (bid, guiApp) in guiByBundle {
                    if let loc = guiApp.localizedName, !loc.isEmpty, procAppName.hasPrefix(loc + " ") {
                        parentBundle = bid
                        break
                    }
                }
            }

            if let pb = parentBundle {
                groupedObjIDs[pb, default: []].append(objID)
                if runningOut {
                    playingBundles.insert(pb)
                }
            }
        }

        // Collect visible apps: priority running apps + any app currently outputting audio + any app with customized volume
        var visibleBundles = Set<String>()
        for bid in priorityBundleIDs {
            if guiByBundle[bid] != nil {
                visibleBundles.insert(bid)
            }
        }
        for bid in playingBundles {
            visibleBundles.insert(bid)
        }
        for (bid, vol) in savedVolumes where vol < 0.995 && guiByBundle[bid] != nil {
            visibleBundles.insert(bid)
        }
        for (bid, muted) in savedMutes where muted && guiByBundle[bid] != nil {
            visibleBundles.insert(bid)
        }

        var entries: [AudioAppEntry] = []
        for bid in visibleBundles {
            guard let app = guiByBundle[bid] else { continue }
            let vol = savedVolumes[bid] ?? 1.0
            let muted = savedMutes[bid] ?? false
            let objs = groupedObjIDs[bid] ?? []
            entries.append(AudioAppEntry(
                bundleID: bid,
                name: app.localizedName ?? bid,
                icon: app.icon,
                processObjectIDs: objs,
                isPlaying: playingBundles.contains(bid),
                volume: vol,
                muted: muted,
                tapActive: activeTaps[bid] != nil
            ))
        }

        // Sort: Chrome & QQ Music & Telegram first, then playing, then alphabetical
        entries.sort { a, b in
            let ia = priorityBundleIDs.firstIndex(of: a.bundleID) ?? 999
            let ib = priorityBundleIDs.firstIndex(of: b.bundleID) ?? 999
            if ia != ib { return ia < ib }
            if a.isPlaying != b.isPlaying { return a.isPlaying }
            return a.name.localizedCompare(b.name) == .orderedAscending
        }
        return entries
    }

    func setAppVolume(bundleID: String, volume: Float) {
        let clamped = max(0.0, min(1.0, volume))
        savedVolumes[bundleID] = clamped
        if clamped > 0.01 && (savedMutes[bundleID] ?? false) {
            savedMutes[bundleID] = false
        }
        persistPrefs()

        if #available(macOS 14.2, *), clamped < 0.995, let tap = activeTaps[bundleID] as? ActiveAppTap {
            // Fast path while dragging: update gain directly without recreating tap
            let muted = savedMutes[bundleID] ?? false
            let gain: Float = muted ? 0.0 : powf(clamped, 1.5)
            tap.setGain(gain)
        } else {
            syncActiveTaps()
        }
    }

    func toggleAppMute(bundleID: String) {
        let cur = savedMutes[bundleID] ?? false
        savedMutes[bundleID] = !cur
        persistPrefs()
        syncActiveTaps()
    }

    func syncActiveTaps() {
        guard #available(macOS 14.2, *) else { return }

        let apps = listAudioApps()
        var byBundle: [String: AudioAppEntry] = [:]
        for a in apps { byBundle[a.bundleID] = a }

        // Remove taps for apps no longer needing one (100% unmuted or exited)
        for bid in Array(activeTaps.keys) {
            guard let entry = byBundle[bid],
                  (entry.muted || entry.volume < 0.995),
                  !entry.processObjectIDs.isEmpty else {
                if let tap = activeTaps.removeValue(forKey: bid) as? ActiveAppTap {
                    tap.stop()
                    usedSlots.remove(tap.slot)
                }
                continue
            }
            // Refresh tap if process list changed (e.g. Chrome spawned a new audio Helper)
            if let tap = activeTaps[bid] as? ActiveAppTap {
                if Set(tap.processObjectIDs) != Set(entry.processObjectIDs) {
                    tap.stop()
                    usedSlots.remove(tap.slot)
                    activeTaps.removeValue(forKey: bid)
                } else {
                    let gain: Float = entry.muted ? 0.0 : powf(entry.volume, 1.5)
                    tap.setGain(gain)
                }
            }
        }

        // Create taps for apps that need attenuation/mute
        for entry in apps {
            guard entry.muted || entry.volume < 0.995 else { continue }
            guard activeTaps[entry.bundleID] == nil else { continue }
            guard !entry.processObjectIDs.isEmpty else { continue }
            guard let slot = allocateSlot() else { continue }

            let gain: Float = entry.muted ? 0.0 : powf(entry.volume, 1.5)
            let tap = ActiveAppTap(
                bundleID: entry.bundleID,
                slot: slot,
                processObjectIDs: entry.processObjectIDs,
                initialGain: gain
            )
            if tap.start() {
                activeTaps[entry.bundleID] = tap
                usedSlots.insert(slot)
            }
        }
    }

    private func allocateSlot() -> Int32? {
        for s in Int32(0)..<Int32(RS_MAX_TAP_SLOTS) {
            if !usedSlots.contains(s) { return s }
        }
        return nil
    }

    private func persistPrefs() {
        let ud = UserDefaults.standard
        var doubleMap: [String: Double] = [:]
        for (k, v) in savedVolumes { doubleMap[k] = Double(v) }
        ud.set(doubleMap, forKey: kPrefVolumes)
        ud.set(savedMutes, forKey: kPrefMutes)
    }

    private func getStringProp(_ id: AudioObjectID, _ sel: AudioObjectPropertySelector) -> String? {
        var addr = AudioObjectPropertyAddress(mSelector: sel, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
        guard AudioObjectHasProperty(id, &addr) else { return nil }
        var cfStr: Unmanaged<CFString>?
        var sz = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(id, &addr, 0, nil, &sz, &cfStr) == noErr else { return nil }
        return cfStr?.takeRetainedValue() as String?
    }

    private func getUInt32Prop(_ id: AudioObjectID, _ sel: AudioObjectPropertySelector) -> UInt32? {
        var addr = AudioObjectPropertyAddress(mSelector: sel, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
        guard AudioObjectHasProperty(id, &addr) else { return nil }
        var val: UInt32 = 0
        var sz = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(id, &addr, 0, nil, &sz, &val) == noErr else { return nil }
        return val
    }
}
