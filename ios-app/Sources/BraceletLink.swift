import Foundation
import CoreBluetooth
import UIKit

/// The app's Bluetooth link to the bracelet.
///
/// The iPhone already holds a system-level connection to the bracelet (for Apple
/// notifications). This class attaches the app to that same link, subscribes to the
/// bracelet's Event characteristic, and asks iOS to keep a pending connection so the
/// app is woken (or relaunched) in the background when the bracelet has something.
/// Relay work (server calls, receipts) lives in Relay.swift.
final class BraceletLink: NSObject, ObservableObject {
    static let shared = BraceletLink()

    static let serviceUUID = CBUUID(string: "8F2C1000-4B6E-4E1A-9D3F-6A2B5C7D0E11")
    static let eventUUID = CBUUID(string: "8F2C1001-4B6E-4E1A-9D3F-6A2B5C7D0E11")
    static let commandUUID = CBUUID(string: "8F2C1002-4B6E-4E1A-9D3F-6A2B5C7D0E11")

    private static let restoreID = "io.tether.companion.central"
    private static let savedPeripheralKey = "braceletPeripheralID"

    // Board -> app event types
    private static let eventPress: UInt8 = 1
    private static let eventCheckPending: UInt8 = 2
    private static let eventPlayResult: UInt8 = 3

    // App -> board commands
    static let commandPlay: UInt8 = 0x01
    static let commandAck: UInt8 = 0x02
    static let commandRegistered: UInt8 = 0x03
    static let commandDelivery: UInt8 = 0x04
    static let commandHello: UInt8 = 0x05

    @Published private(set) var bluetoothState = "Starting"
    @Published private(set) var linkState = "Not connected"
    @Published private(set) var subscribed = false
    @Published private(set) var lastPress = "None yet"

    private var central: CBCentralManager!
    private var peripheral: CBPeripheral?
    private var commandCharacteristic: CBCharacteristic?
    private var lastPressID = ""
    /// Delivery results that found the bracelet away, kept for the next hello.
    private var heldResults: [(bytes: [UInt8], at: Date)] = []
    private let holdWindow: TimeInterval = 15
    private let log = EventLog.shared

    private override init() {
        super.init()
        // The launch reason shows in the next lines ("Relaunched by iOS" = background relaunch).
        log.add("App started")
        central = CBCentralManager(delegate: self, queue: nil, options: [
            CBCentralManagerOptionRestoreIdentifierKey: BraceletLink.restoreID,
            CBCentralManagerOptionShowPowerAlertKey: true,
        ])
    }

    /// Called whenever the app comes to the foreground: repairs a half-restored link.
    func refreshIfNeeded() {
        guard central.state == .poweredOn else { return }
        if let p = peripheral, p.state == .connected {
            if !subscribed || commandCharacteristic == nil {
                log.add("Opened: link up but not listening; looking for the Tether service again")
                p.discoverServices([BraceletLink.serviceUUID])
            } else {
                sayHello()
            }
        } else {
            reconnect()
        }
    }

    /// After a relaunch iOS hands back the peripheral with whatever it had cached.
    /// Rebuild our references from that cache so nothing waits on a discovery that never runs.
    private func adoptCachedState(_ p: CBPeripheral) {
        guard let service = p.services?.first(where: { $0.uuid == BraceletLink.serviceUUID }) else { return }
        for c in service.characteristics ?? [] {
            if c.uuid == BraceletLink.eventUUID { subscribed = c.isNotifying }
            if c.uuid == BraceletLink.commandUUID { commandCharacteristic = c }
        }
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

    /// Tells the board the app is attached on this connection. Without it the board treats
    /// presses as undeliverable and may reconnect once to get iOS to relaunch the app.
    func sayHello() {
        guard isReady else { return }
        send([BraceletLink.commandHello], label: "Hello")
        sendHeldResults()
    }

    /// Sends a delivery result now, or holds it briefly if the bracelet is away.
    func sendResult(_ bytes: [UInt8]) {
        if !send(bytes, label: "Delivery result") {
            heldResults.append((bytes, Date()))
        }
    }

    private func sendHeldResults() {
        let held = heldResults
        heldResults = []
        // An old result is dropped: blinks long after the press would be misleading.
        for item in held where Date().timeIntervalSince(item.at) < holdWindow {
            log.add("Sending a held delivery result")
            sendResult(item.bytes)
        }
    }

    /// Drops the remembered bracelet so this phone can be moved to another one.
    func forgetBracelet() {
        let old = peripheral
        peripheral = nil
        commandCharacteristic = nil
        subscribed = false
        heldResults = []
        UserDefaults.standard.removeObject(forKey: BraceletLink.savedPeripheralKey)
        central.stopScan()
        if let p = old { central.cancelPeripheralConnection(p) }
        linkState = "Forgotten"
        log.add("Bracelet forgotten. Unplug it and remove it in Settings > Bluetooth, pair the new one there, then tap Reconnect.")
    }

    func testFlash() {
        send([BraceletLink.commandPlay], label: "Test flash")
    }

    // MARK: - Writing to the bracelet

    var isReady: Bool {
        guard let p = peripheral else { return false }
        return p.state == .connected && commandCharacteristic != nil
    }

    @discardableResult
    func send(_ bytes: [UInt8], label: String) -> Bool {
        guard let p = peripheral, p.state == .connected, let c = commandCharacteristic else {
            log.add("\(label) not sent: bracelet not ready")
            return false
        }
        p.writeValue(Data(bytes), for: c, type: .withResponse)
        return true
    }

    var appStateName: String {
        switch UIApplication.shared.applicationState {
        case .active: return "foreground"
        case .inactive: return "inactive"
        case .background: return "background"
        @unknown default: return "unknown"
        }
    }

    // MARK: - Finding and attaching to the bracelet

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

    // MARK: - Events from the bracelet

    private func handleEvent(_ b: [UInt8]) {
        guard let type = b.first else { return }
        switch type {
        case BraceletLink.eventPress where b.count >= 15:
            let seq = Int(b[1]) | (Int(b[2]) << 8)
            // The event ID is random, so it stays unique across bracelet restarts.
            let id = Relay.hex(Array(b[7..<15]))
            guard id != lastPressID else { return }
            lastPressID = id
            let time = DateFormatter.localizedString(from: Date(), dateStyle: .none, timeStyle: .medium)
            lastPress = "seq \(seq) at \(time) (\(appStateName))"
            send([BraceletLink.commandAck, UInt8(seq & 0xFF), UInt8((seq >> 8) & 0xFF)], label: "Receipt")
            Relay.shared.submitPress(id: id, seq: seq)

        case BraceletLink.eventCheckPending:
            Relay.shared.fetchPending()

        case BraceletLink.eventPlayResult where b.count >= 10:
            let id = Relay.hex(Array(b[1..<9]))
            Relay.shared.reportResult(id: id, outcome: b[9])

        default:
            log.add("Unknown bracelet event \(type) (\(b.count) bytes)")
        }
    }
}

// MARK: - CBCentralManagerDelegate

extension BraceletLink: CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            bluetoothState = "On"
            if let p = peripheral {
                if p.state == .connected {
                    // Restored while already connected: didConnect won't fire again, so
                    // make sure we are subscribed and know the command characteristic.
                    linkState = "Connected"
                    if !subscribed || commandCharacteristic == nil {
                        p.discoverServices([BraceletLink.serviceUUID])
                    } else {
                        sayHello()
                    }
                } else {
                    central.connect(p, options: nil)
                }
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
            adoptCachedState(p)
            log.add("Relaunched by iOS; bracelet \(p.state == .connected ? "connected" : "not connected"), listening: \(subscribed ? "yes" : "no")")
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        log.add("Found bracelet by scanning")
        attach(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        guard peripheral === self.peripheral else {
            central.cancelPeripheralConnection(peripheral)
            return
        }
        linkState = "Connected"
        log.add("Connected to bracelet (\(appStateName))")
        peripheral.discoverServices([BraceletLink.serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        guard peripheral === self.peripheral else { return }
        log.add("Connect failed: \(error?.localizedDescription ?? "unknown"); retrying")
        central.connect(peripheral, options: nil)
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral,
                        error: Error?) {
        guard peripheral === self.peripheral else { return }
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
            log.add("Tether service not found. Flash current firmware, or forget the bracelet in iPhone Bluetooth settings and pair again.")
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
            log.add("Listening to the bracelet")
            sayHello()
            Relay.shared.reconcile()
        } else {
            log.add("Could not listen to the bracelet: \(error?.localizedDescription ?? "not notifying")")
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard characteristic.uuid == BraceletLink.eventUUID, error == nil,
              let data = characteristic.value, !data.isEmpty else { return }
        handleEvent([UInt8](data))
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
