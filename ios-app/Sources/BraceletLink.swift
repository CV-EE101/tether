import Foundation
import CoreBluetooth
import UIKit

/// The app's Bluetooth link to the bracelet.
///
/// The iPhone already holds a system-level connection to the bracelet (for Apple
/// notifications). This class attaches the app to that same link, subscribes to the
/// bracelet's Event characteristic, and asks iOS to keep a pending connection so the
/// app is woken (or relaunched) in the background when the bracelet sends a press.
final class BraceletLink: NSObject, ObservableObject {
    static let shared = BraceletLink()

    static let serviceUUID = CBUUID(string: "8F2C1000-4B6E-4E1A-9D3F-6A2B5C7D0E11")
    static let eventUUID = CBUUID(string: "8F2C1001-4B6E-4E1A-9D3F-6A2B5C7D0E11")
    static let commandUUID = CBUUID(string: "8F2C1002-4B6E-4E1A-9D3F-6A2B5C7D0E11")

    private static let restoreID = "io.tether.companion.central"
    private static let savedPeripheralKey = "braceletPeripheralID"

    private static let eventDoublePress: UInt8 = 1
    private static let commandPlay: UInt8 = 0x01
    private static let commandAck: UInt8 = 0x02

    @Published private(set) var bluetoothState = "Starting"
    @Published private(set) var linkState = "Not connected"
    @Published private(set) var subscribed = false
    @Published private(set) var lastPress = "None yet"

    private var central: CBCentralManager!
    private var peripheral: CBPeripheral?
    private var commandCharacteristic: CBCharacteristic?
    private var lastPressKey = ""
    private var pressTask: UIBackgroundTaskIdentifier = .invalid
    private let log = EventLog.shared

    private override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: nil, options: [
            CBCentralManagerOptionRestoreIdentifierKey: BraceletLink.restoreID,
            CBCentralManagerOptionShowPowerAlertKey: true,
        ])
    }

    // MARK: - Actions from the screen

    func reconnect() {
        guard central.state == .poweredOn else {
            log.add("Bluetooth is not on")
            return
        }
        if let p = peripheral, p.state == .connected {
            if subscribed && commandCharacteristic != nil {
                log.add("Already connected and listening")
            } else {
                p.discoverServices([BraceletLink.serviceUUID])
            }
            return
        }
        peripheral = nil
        findBracelet()
    }

    func testFlash() {
        sendCommand([BraceletLink.commandPlay], label: "Test flash")
    }

    // MARK: - Finding and attaching to the bracelet

    private var appStateName: String {
        switch UIApplication.shared.applicationState {
        case .active: return "foreground"
        case .inactive: return "inactive"
        case .background: return "background"
        @unknown default: return "unknown"
        }
    }

    private func findBracelet() {
        let connected = central.retrieveConnectedPeripherals(withServices: [BraceletLink.serviceUUID])
        if let p = connected.first {
            log.add("Found bracelet on the iPhone's existing connection")
            attach(p)
            return
        }
        if let saved = UserDefaults.standard.string(forKey: BraceletLink.savedPeripheralKey),
           let id = UUID(uuidString: saved),
           let p = central.retrievePeripherals(withIdentifiers: [id]).first {
            log.add("Waiting for the known bracelet to connect")
            attach(p)
            return
        }
        log.add("Scanning for the bracelet")
        linkState = "Scanning"
        central.scanForPeripherals(withServices: [BraceletLink.serviceUUID], options: nil)
    }

    private func attach(_ p: CBPeripheral) {
        central.stopScan()
        peripheral = p
        p.delegate = self
        UserDefaults.standard.set(p.identifier.uuidString, forKey: BraceletLink.savedPeripheralKey)
        linkState = "Connecting"
        // No timeout: iOS keeps this request pending and wakes the app when the bracelet connects.
        central.connect(p, options: nil)
    }

    // MARK: - Presses

    private func handlePress(seq: Int, uptimeMs: Int) {
        let key = "\(seq)-\(uptimeMs)"
        guard key != lastPressKey else { return }
        lastPressKey = key

        let receivedAt = Date()
        let state = appStateName
        beginPressTask()

        log.add("DOUBLE PRESS seq \(seq) received (\(state))")
        let time = DateFormatter.localizedString(from: receivedAt, dateStyle: .none, timeStyle: .medium)
        lastPress = "seq \(seq) at \(time) (\(state))"

        sendCommand([BraceletLink.commandAck, UInt8(seq & 0xFF), UInt8((seq >> 8) & 0xFF)], label: "Receipt")

        ServerClient.logPress(seq: seq, boardUptimeMs: uptimeMs, receivedAt: receivedAt, appState: state) { result in
            EventLog.shared.add("Press seq \(seq): \(result)")
            DispatchQueue.main.async {
                BraceletLink.shared.endPressTask()
            }
        }
    }

    private func beginPressTask() {
        endPressTask()
        pressTask = UIApplication.shared.beginBackgroundTask(withName: "tether-press") {
            BraceletLink.shared.endPressTask()
        }
    }

    fileprivate func endPressTask() {
        if pressTask != .invalid {
            UIApplication.shared.endBackgroundTask(pressTask)
            pressTask = .invalid
        }
    }

    private func sendCommand(_ bytes: [UInt8], label: String) {
        guard let p = peripheral, p.state == .connected, let c = commandCharacteristic else {
            log.add("\(label) not sent: bracelet not ready")
            return
        }
        p.writeValue(Data(bytes), for: c, type: .withResponse)
        log.add("\(label) sent to bracelet")
    }
}

// MARK: - CBCentralManagerDelegate

extension BraceletLink: CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            bluetoothState = "On"
            if let p = peripheral {
                if p.state != .connected { central.connect(p, options: nil) }
            } else {
                findBracelet()
            }
        case .poweredOff:
            bluetoothState = "Off"
        case .unauthorized:
            bluetoothState = "Not allowed: Settings > Tether > Bluetooth"
        case .unsupported:
            bluetoothState = "Unsupported"
        case .resetting:
            bluetoothState = "Resetting"
        default:
            bluetoothState = "Unknown"
        }
    }

    func centralManager(_ central: CBCentralManager, willRestoreState dict: [String: Any]) {
        if let restored = dict[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral],
           let p = restored.first {
            peripheral = p
            p.delegate = self
            log.add("Relaunched by iOS in the background; bracelet link restored")
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        log.add("Found bracelet by scanning")
        attach(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        linkState = "Connected"
        log.add("Connected to bracelet (\(appStateName))")
        peripheral.discoverServices([BraceletLink.serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        log.add("Connect failed: \(error?.localizedDescription ?? "unknown"); retrying")
        central.connect(peripheral, options: nil)
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral,
                        error: Error?) {
        subscribed = false
        commandCharacteristic = nil
        linkState = "Waiting for bracelet"
        log.add("Bracelet disconnected (\(appStateName)); waiting for it to return")
        central.connect(peripheral, options: nil)
    }
}

// MARK: - CBPeripheralDelegate

extension BraceletLink: CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let service = peripheral.services?.first(where: { $0.uuid == BraceletLink.serviceUUID }) else {
            log.add("Tether service not found. Flash tether-04, or forget Tether-A in iPhone Bluetooth settings and pair again.")
            return
        }
        peripheral.discoverCharacteristics([BraceletLink.eventUUID, BraceletLink.commandUUID], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for c in service.characteristics ?? [] {
            if c.uuid == BraceletLink.eventUUID {
                peripheral.setNotifyValue(true, for: c)
            } else if c.uuid == BraceletLink.commandUUID {
                commandCharacteristic = c
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic,
                    error: Error?) {
        guard characteristic.uuid == BraceletLink.eventUUID else { return }
        subscribed = characteristic.isNotifying && error == nil
        if subscribed {
            log.add("Listening for double presses")
        } else {
            log.add("Could not listen for presses: \(error?.localizedDescription ?? "not notifying")")
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard characteristic.uuid == BraceletLink.eventUUID, error == nil,
              let data = characteristic.value, data.count >= 7 else { return }
        let b = [UInt8](data)
        guard b[0] == BraceletLink.eventDoublePress else { return }
        let seq = Int(b[1]) | (Int(b[2]) << 8)
        let uptime = Int(b[3]) | (Int(b[4]) << 8) | (Int(b[5]) << 16) | (Int(b[6]) << 24)
        handlePress(seq: seq, uptimeMs: uptime)
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        if let error = error {
            log.add("Write to bracelet failed: \(error.localizedDescription)")
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didModifyServices invalidatedServices: [CBService]) {
        subscribed = false
        commandCharacteristic = nil
        log.add("Bracelet services changed; looking again")
        peripheral.discoverServices([BraceletLink.serviceUUID])
    }
}
