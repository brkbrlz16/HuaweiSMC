// hwsmc - user-space helper and command-line tool for HuaweiSMC.kext
//
//   hwsmc daemon            run as LaunchAgent: mic mute (Fn+F7), airplane (Fn+F9),
//                           slow-charger warning (event 0x296), mic LED follows mute
//   hwsmc status            show what the kext reports
//   hwsmc kbdtimeout N      backlight timeout: 0 (never), 5, 10, 15, 30, 60, 300 s
//   hwsmc micled 0|1        mic LED off / on
//   hwsmc chargelimit off|50..100   kext-enforced charge limit (overrides macOS's while on)
//   hwsmc perf on|off|status  Huawei performance mode (firmware: 54 W on AC, 45 W balanced)
//   hwsmc mic               toggle mic mute (same as Fn+F7)
//   hwsmc airplane          toggle airplane mode (same as Fn+F9)
//
// The daemon does not poll: it waits for kext messages and CoreAudio change events.

import Foundation
import IOKit
import IOKit.ps
import CoreAudio
import CoreWLAN

// MARK: - Event codes (must match the kext)

let EV_MICMUTE: UInt32  = 0x287
let EV_AIRPLANE: UInt32 = 0x289
let EV_HUAWEIKEY: UInt32 = 0x28A
let EV_SLOWCHG: UInt32  = 0x296
let EV_PERF_OFF: UInt32 = 0x2A0
let EV_PERF_ON: UInt32  = 0x2A1
let EV_PERF_REFUSED: UInt32 = 0x2A6
// iokit_vendor_specific_msg(0x101); the kext also publishes it as "event-message-type"
var eventMessageType: UInt32 = 0xE3FF_8101

let defaults = UserDefaults(suiteName: "com.local.hwsmc") ?? UserDefaults.standard

func hlog(_ s: String) {
    let f = DateFormatter()
    f.dateFormat = "yyyy-MM-dd HH:mm:ss"
    FileHandle.standardError.write("[\(f.string(from: Date()))] \(s)\n".data(using: .utf8)!)
}

// MARK: - Kext access

func findService() -> io_service_t {
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HuaweiSMCWMI"))
}

func getProp(_ service: io_service_t, _ key: String) -> Any? {
    return IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
        .takeRetainedValue()
}

@discardableResult
func setProp(_ key: String, _ value: Int) -> Bool {
    let svc = findService()
    guard svc != 0 else { hlog("HuaweiSMC kext not found"); return false }
    defer { IOObjectRelease(svc) }
    let r = IORegistryEntrySetCFProperty(svc, key as CFString, NSNumber(value: value))
    if r != KERN_SUCCESS { hlog("setting \(key)=\(value) failed (0x\(String(UInt32(bitPattern: r), radix: 16)))") }
    return r == KERN_SUCCESS
}

// MARK: - Battery

/// Battery charge in percent, as macOS shows it. nil if it can't be read
/// (then nothing is blocked).
func batteryPercent() -> Int? {
    guard let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
          let list = IOPSCopyPowerSourcesList(info)?.takeRetainedValue() as? [CFTypeRef] else { return nil }
    for ps in list {
        guard let d = IOPSGetPowerSourceDescription(info, ps)?.takeUnretainedValue() as? [String: Any],
              (d[kIOPSTypeKey] as? String) == kIOPSInternalBatteryType,
              let cur = d[kIOPSCurrentCapacityKey] as? Int,
              let max = d[kIOPSMaxCapacityKey] as? Int, max > 0 else { continue }
        return cur * 100 / max
    }
    return nil
}

/// PC Manager's rule: performance mode needs at least this much battery.
/// (The firmware itself only checks that the charger is connected.)
let PERF_MIN_BATTERY = 20

/// Ask the kext for a fresh snapshot (works with Diagnostics off too).
func refreshSnapshot() {
    _ = setProp("HWSMC-Refresh", 1)
}

/// Battery percent and whether a charger is connected, as macOS sees them.
func powerInfo() -> (pct: Int?, onAC: Bool) {
    let pct = batteryPercent()
    var onAC = false
    if let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
       let src = IOPSGetProvidingPowerSourceType(info)?.takeUnretainedValue() {
        onAC = (src as String) == kIOPSACPowerValue
    }
    return (pct, onAC)
}

/// Huawei key (Fn+F10): placeholder for opening the future HuaweiSMC app.
/// For now, a one-shot status notification. Reads happen only on the key press.
func showStatusNotification() {
    refreshSnapshot()
    let svc = findService()
    guard svc != 0 else { notify("HuaweiSMC", "The HuaweiSMC kext isn't loaded."); return }
    defer { IOObjectRelease(svc) }
    func num(_ k: String) -> Int? { (getProp(svc, k) as? NSNumber)?.intValue }

    let p = powerInfo()
    var battery = p.pct.map { "Battery \($0)%" } ?? "Battery"
    let power = getProp(svc, "power") as? [String: Any]
    func pw(_ k: String) -> Int? { (power?[k] as? NSNumber)?.intValue }
    if p.onAC {
        if let w = num("charger-watts"), w > 0 { battery += " · \(w) W charger" } else { battery += " · on AC" }
        if let port = power?["charger-port"] as? String, port != "none" { battery += " (\(port) port)" }
    } else {
        battery += " · on battery"
        if let sys = pw("system-mw"), sys > 0 {
            battery += String(format: " · using %.1f W", Double(sys) / 1000)
        }
    }

    var parts: [String] = []
    parts.append(num("perf-mode") == 1 ? "Performance mode" : "Balanced mode")
    if let t = getProp(svc, "temperatures-c") as? [String: Any], let c = (t["cpu"] as? NSNumber)?.intValue {
        parts.append("CPU \(c) °C")
    }
    if let l = num("fan-left-rpm"), let r = num("fan-right-rpm") {
        parts.append(l == 0 && r == 0 ? "fans off" : "fans \(l)/\(r) rpm")
    }
    if let ctl = num("charge-control"), ctl > 0 {
        parts.append("charge limit \(ctl)% (hwsmc)")
    } else if let stop = num("charge-stop-pct") {
        parts.append(stop >= 100 ? "no charge limit" : "charge limit \(stop)%")
    }
    notify("MateBook Status", parts.joined(separator: " · "), subtitle: battery)
}

// MARK: - Notifications

func notify(_ title: String, _ text: String, subtitle: String? = nil) {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
    let esc = { (s: String) in s.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"") }
    var script = "display notification \"\(esc(text))\" with title \"\(esc(title))\""
    if let sub = subtitle { script += " subtitle \"\(esc(sub))\"" }
    p.arguments = ["-e", script]
    try? p.run()
}

// MARK: - Microphone

func defaultInputDevice() -> AudioObjectID {
    var addr = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyDefaultInputDevice,
                                          mScope: kAudioObjectPropertyScopeGlobal,
                                          mElement: kAudioObjectPropertyElementMain)
    var dev = AudioObjectID(0)
    var size = UInt32(MemoryLayout<AudioObjectID>.size)
    AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &dev)
    return dev
}

func inputAddr(_ selector: AudioObjectPropertySelector, _ element: UInt32) -> AudioObjectPropertyAddress {
    return AudioObjectPropertyAddress(mSelector: selector, mScope: kAudioDevicePropertyScopeInput, mElement: element)
}

/// Elements (main, 1, 2) that have a settable property on this device.
func settableElements(_ dev: AudioObjectID, _ selector: AudioObjectPropertySelector) -> [UInt32] {
    var out: [UInt32] = []
    for el in [kAudioObjectPropertyElementMain, 1, 2] {
        var a = inputAddr(selector, el)
        guard AudioObjectHasProperty(dev, &a) else { continue }
        var settable: DarwinBoolean = false
        if AudioObjectIsPropertySettable(dev, &a, &settable) == noErr && settable.boolValue {
            out.append(el)
        }
    }
    return out
}

func getMute(_ dev: AudioObjectID, _ el: UInt32) -> Bool? {
    var a = inputAddr(kAudioDevicePropertyMute, el)
    var v: UInt32 = 0
    var size = UInt32(MemoryLayout<UInt32>.size)
    return AudioObjectGetPropertyData(dev, &a, 0, nil, &size, &v) == noErr ? (v != 0) : nil
}

func setMute(_ dev: AudioObjectID, _ el: UInt32, _ on: Bool) {
    var a = inputAddr(kAudioDevicePropertyMute, el)
    var v: UInt32 = on ? 1 : 0
    AudioObjectSetPropertyData(dev, &a, 0, nil, UInt32(MemoryLayout<UInt32>.size), &v)
}

func getVolume(_ dev: AudioObjectID, _ el: UInt32) -> Float32? {
    var a = inputAddr(kAudioDevicePropertyVolumeScalar, el)
    var v: Float32 = 0
    var size = UInt32(MemoryLayout<Float32>.size)
    return AudioObjectGetPropertyData(dev, &a, 0, nil, &size, &v) == noErr ? v : nil
}

func setVolume(_ dev: AudioObjectID, _ el: UInt32, _ v: Float32) {
    var a = inputAddr(kAudioDevicePropertyVolumeScalar, el)
    var val = v
    AudioObjectSetPropertyData(dev, &a, 0, nil, UInt32(MemoryLayout<Float32>.size), &val)
}

/// Is the default input muted? Uses the mute property if the device has one,
/// otherwise treats input volume 0 as muted.
func micIsMuted() -> Bool {
    let dev = defaultInputDevice()
    guard dev != 0 else { return false }
    let muteEls = settableElements(dev, kAudioDevicePropertyMute)
    if let el = muteEls.first, let m = getMute(dev, el) { return m }
    let volEls = settableElements(dev, kAudioDevicePropertyVolumeScalar)
    let vols = volEls.compactMap { getVolume(dev, $0) }
    guard !vols.isEmpty else { return false }
    return (vols.max() ?? 1) <= 0.0001
}

func toggleMic() {
    let dev = defaultInputDevice()
    guard dev != 0 else { hlog("no default input device"); return }
    let muteEls = settableElements(dev, kAudioDevicePropertyMute)
    if !muteEls.isEmpty {
        let muted = getMute(dev, muteEls[0]) ?? false
        for el in muteEls { setMute(dev, el, !muted) }
        hlog("mic \(muted ? "unmuted" : "muted") (mute property)")
    } else {
        let volEls = settableElements(dev, kAudioDevicePropertyVolumeScalar)
        guard !volEls.isEmpty else { hlog("input device has no mute or volume control"); return }
        let current = volEls.compactMap { getVolume(dev, $0) }.max() ?? 0
        if current > 0.0001 {
            defaults.set(Double(current), forKey: "savedInputVolume")
            for el in volEls { setVolume(dev, el, 0) }
            hlog("mic muted (volume 0, saved \(current))")
        } else {
            let restore = Float32(defaults.object(forKey: "savedInputVolume") as? Double ?? 0.75)
            for el in volEls { setVolume(dev, el, restore) }
            hlog("mic unmuted (volume \(restore))")
        }
    }
    updateMicLED()
}

var lastLED: Int = -1
func updateMicLED() {
    let on = micIsMuted() ? 1 : 0
    if on != lastLED {
        if setProp("HWSMC-MicLED", on) { lastLED = on }
    }
}

/// Watch the default input device (and its mute/volume) so the LED follows
/// mutes from anywhere (Control Center, apps). Event-driven, no polling.
var watchedDevices = Set<AudioObjectID>()
func watchMic() {
    let dev = defaultInputDevice()
    if dev != 0 && !watchedDevices.contains(dev) {
        watchedDevices.insert(dev)
        for sel in [kAudioDevicePropertyMute, kAudioDevicePropertyVolumeScalar] {
            for el in [kAudioObjectPropertyElementMain, 1, 2] {
                var a = inputAddr(sel, el)
                if AudioObjectHasProperty(dev, &a) {
                    AudioObjectAddPropertyListenerBlock(dev, &a, DispatchQueue.main) { _, _ in updateMicLED() }
                }
            }
        }
    }
    updateMicLED()
}

func watchDefaultInputChanges() {
    var a = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyDefaultInputDevice,
                                       mScope: kAudioObjectPropertyScopeGlobal,
                                       mElement: kAudioObjectPropertyElementMain)
    AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &a, DispatchQueue.main) { _, _ in
        watchMic()
    }
}

// MARK: - Airplane mode (Wi-Fi + Bluetooth)

typealias BTGetPower = @convention(c) () -> Int32
typealias BTSetPower = @convention(c) (Int32) -> Void
let btHandle = dlopen("/System/Library/Frameworks/IOBluetooth.framework/IOBluetooth", RTLD_LAZY)
let btGet: BTGetPower? = {
    guard let h = btHandle, let s = dlsym(h, "IOBluetoothPreferenceGetControllerPowerState") else { return nil }
    return unsafeBitCast(s, to: BTGetPower.self)
}()
let btSet: BTSetPower? = {
    guard let h = btHandle, let s = dlsym(h, "IOBluetoothPreferenceSetControllerPowerState") else { return nil }
    return unsafeBitCast(s, to: BTSetPower.self)
}()

func toggleAirplane() {
    let wifi = CWWiFiClient.shared().interface()
    let wifiOn = wifi?.powerOn() ?? false
    let btOn = (btGet?() ?? 0) != 0
    let inAirplane = defaults.bool(forKey: "airplane")

    if !inAirplane {
        defaults.set(wifiOn, forKey: "savedWifi")
        defaults.set(btOn, forKey: "savedBT")
        defaults.set(true, forKey: "airplane")
        do { try wifi?.setPower(false) } catch { hlog("Wi-Fi off failed: \(error)") }
        btSet?(0)
        hlog("airplane ON (Wi-Fi was \(wifiOn), Bluetooth was \(btOn))")
        notify("Airplane mode", "On: Wi-Fi and Bluetooth are off")
    } else {
        var w = defaults.bool(forKey: "savedWifi")
        var b = defaults.bool(forKey: "savedBT")
        if !w && !b { w = true; b = true }        // nothing was on: turn both on
        defaults.set(false, forKey: "airplane")
        if w { do { try wifi?.setPower(true) } catch { hlog("Wi-Fi on failed: \(error)") } }
        if b { btSet?(1) }
        hlog("airplane OFF (restored Wi-Fi \(w), Bluetooth \(b))")
        notify("Airplane mode", "Off")
    }
}

// MARK: - Daemon

/// Some events arrive twice (the firmware's STUB method and the EC both announce
/// a performance mode change) or repeatedly (a charger renegotiating). Suppress
/// repeats of the same code within a short window.
var lastEventTime: [UInt32: Date] = [:]
func isRepeat(_ code: UInt32) -> Bool {
    let window: TimeInterval
    switch code {
    case EV_PERF_ON, EV_PERF_OFF, EV_PERF_REFUSED: window = 3
    case EV_SLOWCHG: window = 30
    case EV_HUAWEIKEY: window = 1
    default: return false
    }
    let now = Date()
    if let last = lastEventTime[code], now.timeIntervalSince(last) < window { return true }
    lastEventTime[code] = now
    return false
}

var perfRevertedAt: Date?

func handleEvent(_ code: UInt32) {
    hlog(String(format: "event 0x%x", code))
    if isRepeat(code) { hlog("  (repeat, ignored)"); return }
    switch code {
    case EV_MICMUTE:  toggleMic()
    case EV_AIRPLANE: toggleAirplane()
    case EV_HUAWEIKEY:
        // In GlobeKey=HuaweiKey mode this key is the Globe key; leave it alone.
        let svc = findService()
        let globe = svc != 0 ? (getProp(svc, "globe-mode") as? String) : nil
        if svc != 0 { IOObjectRelease(svc) }
        if globe == "HuaweiKey" { return }
        showStatusNotification()
    case EV_SLOWCHG:
        // Give the EC a few seconds to settle on the charger's wattage.
        DispatchQueue.main.asyncAfter(deadline: .now() + 6) {
            refreshSnapshot()
            var watts = 0
            let svc = findService()
            if svc != 0 {
                if let w = getProp(svc, "charger-watts") as? NSNumber { watts = w.intValue }
                IOObjectRelease(svc)
            }
            if watts == 0 {
                notify("Charger Not Supported", "This charger isn't supplying power. Your Mac isn't charging.")
            } else {
                notify("Slow Charger", "This charger supplies \(watts) W. Use a higher-wattage charger to charge at full speed.")
            }
        }
    case EV_PERF_ON:
        // Fn+P bypasses `hwsmc perf on`, so apply the battery rule here too.
        if let pct = batteryPercent(), pct < PERF_MIN_BATTERY {
            hlog("  battery \(pct)%: below \(PERF_MIN_BATTERY)%, switching back to balanced")
            perfRevertedAt = Date()
            setProp("HWSMC-Perf", 0)
            notify("Performance Mode", "Performance mode needs at least \(PERF_MIN_BATTERY)% battery.")
            return
        }
        notify("Performance Mode", "On: the processor may use up to 54 W while plugged in.")
    case EV_PERF_OFF:
        // Silent when it's our own revert from the battery rule.
        if let t = perfRevertedAt, Date().timeIntervalSince(t) < 5 { perfRevertedAt = nil; return }
        notify("Performance Mode", "Off: balanced (up to 45 W).")
    case EV_PERF_REFUSED:
        notify("Performance Mode", "Performance mode needs the charger connected.")
    default: break
    }
}

var notifyPort: IONotificationPortRef?
var retainedTimer: DispatchSourceTimer?
var interestNotification: io_object_t = 0

func attachToKext() -> Bool {
    let svc = findService()
    guard svc != 0 else { return false }
    if let t = getProp(svc, "event-message-type") as? NSNumber { eventMessageType = t.uint32Value }

    notifyPort = IONotificationPortCreate(kIOMainPortDefault)
    IONotificationPortSetDispatchQueue(notifyPort, DispatchQueue.main)
    let cb: IOServiceInterestCallback = { _, _, messageType, messageArgument in
        if messageType == eventMessageType {
            let code = UInt32(truncatingIfNeeded: UInt(bitPattern: messageArgument))
            handleEvent(code)
        }
    }
    let r = IOServiceAddInterestNotification(notifyPort, svc, kIOGeneralInterest, cb, nil, &interestNotification)
    IOObjectRelease(svc)
    if r != KERN_SUCCESS { hlog("could not listen to the kext (0x\(String(UInt32(bitPattern: r), radix: 16)))"); return false }
    hlog(String(format: "listening to HuaweiSMC events (message type 0x%08x)", eventMessageType))
    let limit = defaults.integer(forKey: "chargeLimit")
    if limit >= 50 && limit <= 100 {
        setProp("HWSMC-ChargeLimit", limit)
        hlog("re-applied charge limit \(limit)%")
    }
    return true
}

func runDaemon() -> Never {
    hlog("hwsmc daemon starting")
    watchDefaultInputChanges()
    watchMic()
    if !attachToKext() {
        // kext not up yet: retry every 5 s until it is (startup only)
        hlog("HuaweiSMC kext not found yet, retrying")
        let t = DispatchSource.makeTimerSource(queue: .main)
        t.schedule(deadline: .now() + 5, repeating: 5)
        t.setEventHandler {
            if attachToKext() { t.cancel(); updateMicLED() }
        }
        t.resume()
        retainedTimer = t
    }
    dispatchMain()
}
// MARK: - CLI

func status() {
    refreshSnapshot()
    let svc = findService()
    guard svc != 0 else { print("HuaweiSMC kext not found"); exit(1) }
    defer { IOObjectRelease(svc) }
    let keys = ["build", "globe-mode", "ssdt-hwsmc", "fkeymode-macos", "fnlock-desired", "fnlock-state",
                "fnlock-sync-applied", "globe-sent", "kbd-backlight-level", "kbd-backlight-timeout",
                "mic-led", "charger-watts", "fan-left-rpm", "fan-right-rpm", "temperatures-c",
                "events-total", "event-last", "events-micmute", "events-airplane", "events-huaweikey",
                "events-slowcharger", "controls-applied",
                "wakes", "seconds-since-wake", "ec-direct", "ec-path", "ec-found-after-tries", "wake-notifier", "probe-raw-04", "mic-led-ec",
                "charge-start-pct", "charge-stop-pct", "charge-control", "charge-reapplied", "perf-mode", "fn-priority", "power", "fw-power-limits-w", "battery-details",
                "smc-keys", "smc-handler", "smc-submitted", "smc-submit-ret", "acpi-calls"]
    for k in keys {
        if let v = getProp(svc, k) { print("\(k): \(v)") }
    }
    print("mic muted (macOS): \(micIsMuted())")
}

func usage() -> Never {
    print("""
    usage: hwsmc status
           hwsmc kbdtimeout 0|5|10|15|30|60|300
           hwsmc micled 0|1
           hwsmc chargelimit off|50..100
           hwsmc perf on|off|status
           hwsmc fnpriority functions|hotkeys|status
           hwsmc ecdump
           hwsmc mic
           hwsmc airplane
           hwsmc daemon
    """)
    exit(2)
}

let args = CommandLine.arguments
guard args.count >= 2 else { usage() }
switch args[1] {
case "daemon":
    runDaemon()
case "status":
    status()
case "kbdtimeout":
    guard args.count == 3, let v = Int(args[2]), [0, 5, 10, 15, 30, 60, 300].contains(v) else { usage() }
    exit(setProp("HWSMC-KbdTimeout", v) ? 0 : 1)
case "micled":
    guard args.count == 3, let v = Int(args[2]), (0...1).contains(v) else { usage() }
    exit(setProp("HWSMC-MicLED", v) ? 0 : 1)
case "chargelimit":
    guard args.count == 3 else { usage() }
    let v: Int
    if args[2] == "off" { v = 0 }
    else if let n = Int(args[2]), (50...100).contains(n) { v = n }
    else { usage() }
    defaults.set(v, forKey: "chargeLimit")
    defaults.synchronize()
    if setProp("HWSMC-ChargeLimit", v) {
        if v == 0 {
            print("Charge control off. macOS manages the charge limit again (applies from its next write, at the latest after a reboot).")
        } else {
            print("Charge limit \(v == 100 ? "100% (Huawei fixed-full: 95/100)" : "\(v)% (starts charging below \(v - 5)%)").")
            print("Warning: while this is on, macOS's own charge limit setting is ignored.")
        }
        exit(0)
    }
    exit(1)
case "perf":
    guard args.count == 3 else { usage() }
    switch args[2] {
    case "on":
        if let pct = batteryPercent(), pct < PERF_MIN_BATTERY {
            print("Battery is at \(pct)%. Performance mode needs at least \(PERF_MIN_BATTERY)%.")
            exit(1)
        }
        exit(setProp("HWSMC-Perf", 1) ? 0 : 1)
    case "off": exit(setProp("HWSMC-Perf", 0) ? 0 : 1)
    case "status":
        let svc = findService()
        guard svc != 0 else { print("HuaweiSMC kext not found"); exit(1) }
        let v = (getProp(svc, "perf-mode") as? NSNumber)?.intValue ?? -1
        IOObjectRelease(svc)
        print(v == 1 ? "performance (up to 54 W on AC)" : v == 0 ? "balanced (up to 45 W)" : "unknown")
    default: usage()
    }
case "ecdump":
    // Read-only dump of all 256 EC registers (for finding unknown values).
    guard setProp("HWSMC-ECDump", 1) else { exit(1) }
    let svc = findService()
    guard svc != 0, let raw = getProp(svc, "ec-dump") as? Data, raw.count == 256 else { print("no dump"); exit(1) }
    let d = [UInt8](raw)
    IOObjectRelease(svc)
    print("     " + (0..<16).map { String(format: "%02X", $0) }.joined(separator: " "))
    for row in 0..<16 {
        let bytes = (0..<16).map { String(format: "%02X", d[row * 16 + $0]) }.joined(separator: " ")
        print(String(format: "%02X:  ", row * 16) + bytes)
    }
case "fnpriority":
    // PC Manager's "Prioritise functions / hotkeys". Stored in the EC, so it
    // also applies in Windows (PC Manager reads it back).
    guard args.count == 3 else { usage() }
    switch args[2] {
    case "functions": exit(setProp("HWSMC-FnPriority", 1) ? 0 : 1)
    case "hotkeys":   exit(setProp("HWSMC-FnPriority", 0) ? 0 : 1)
    case "status":
        refreshSnapshot()
        let svc = findService()
        guard svc != 0 else { print("HuaweiSMC kext not found"); exit(1) }
        print((getProp(svc, "fn-priority") as? String) ?? "unknown")
        IOObjectRelease(svc)
    default: usage()
    }
case "mic":
    toggleMic()
case "airplane":
    toggleAirplane()
default:
    usage()
}
