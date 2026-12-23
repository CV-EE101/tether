import Foundation

/// The relay between this phone's bracelet and the partner's, through the Tether server.
///
/// Sending:   press -> POST /api/events (retries keep the ID) -> quick tick on accept
///            -> poll /api/status for up to 10 s -> confirmed / failed / unconfirmed to the board.
/// Receiving: board saw a Tether alert -> GET /api/pending -> PLAY each live event on the board
///            -> board reports completed / muted / expired / duplicate -> POST /api/receipts.
/// Late outcomes are logged on the next wake but never shown as a late success.
final class Relay: ObservableObject {
    static let shared = Relay()

    @Published private(set) var lastDelivery = "Nothing sent yet"

    private let log = EventLog.shared
    private let senderWindow: TimeInterval = 15
    private let unconfirmedKey = "unconfirmedEventIDs"

    // Receiving work in progress: event IDs waiting for a playback result.
    private var awaitingResults: Set<String> = []
    private var receiveWork: BackgroundWork?

    // MARK: - Helpers

    static func hex(_ bytes: [UInt8]) -> String {
        bytes.map { String(format: "%02x", $0) }.joined()
    }

    static func bytes(fromHex hex: String) -> [UInt8]? {
        guard hex.count == 16 else { return nil }
        var out: [UInt8] = []
        var index = hex.startIndex
        while index < hex.endIndex {
            let next = hex.index(index, offsetBy: 2)
            guard let byte = UInt8(hex[index..<next], radix: 16) else { return nil }
            out.append(byte)
            index = next
        }
        return out
    }

    private func short(_ id: String) -> String { String(id.prefix(6)) }

    private func sendDelivery(_ id: String, status: UInt8) {
        guard let idBytes = Relay.bytes(fromHex: id) else { return }
        BraceletLink.shared.sendResult([BraceletLink.commandDelivery] + idBytes + [status])
    }

    // MARK: - Sending

    func submitPress(id: String, seq: Int) {
        let work = BackgroundWork("tether-send")
        guard RelaySettings.isPaired else {
            log.add("Press \(short(id)): app not paired with the server")
            sendDelivery(id, status: 2)
            work.end()
            return
        }
        log.add("Press \(short(id)) (seq \(seq), \(BraceletLink.shared.appStateName)): sending")
        postEvent(id: id, seq: seq, attempt: 1, started: Date(), work: work)
    }

    private func postEvent(id: String, seq: Int, attempt: Int, started: Date, work: BackgroundWork) {
        RelayClient.call("POST", "/api/events", body: ["id": id, "pattern": 1],
                         timing: { self.log.add("Press \(self.short(id)) upload: \($0)") }) { r in
            if r.ok, r.body["accepted"] as? Bool == true {
                let ms = Int(Date().timeIntervalSince(started) * 1000)
                let push = r.body["pushStatus"] as? Int ?? 0
                self.log.add("Press \(self.short(id)): server accepted in \(ms) ms, partner alert HTTP \(push)")
                BraceletLink.shared.send([BraceletLink.commandRegistered, UInt8(seq & 0xFF), UInt8((seq >> 8) & 0xFF)],
                                         label: "Registered tick")
                self.lastDelivery = "\(self.short(id)): waiting for partner"
                // The delivery window starts when the server has the event, not at the press,
                // so a slow upload (for example right after a restart) isn't counted against it.
                self.trackDelivery(id: id, pressedAt: started, acceptedAt: Date(), work: work)
            } else if r.httpStatus == 0 && attempt < 3 {
                // Network trouble: retry with the same ID so the server accepts it only once.
                self.log.add("Press \(self.short(id)): \(r.error ?? "no response"); retry \(attempt + 1)")
                DispatchQueue.main.asyncAfter(deadline: .now() + Double(attempt)) {
                    self.postEvent(id: id, seq: seq, attempt: attempt + 1, started: started, work: work)
                }
            } else {
                self.log.add("Press \(self.short(id)) not sent: \(r.error ?? "HTTP \(r.httpStatus)")")
                self.lastDelivery = "\(self.short(id)): not sent"
                self.sendDelivery(id, status: 2)
                work.end()
            }
        }
    }

    private func trackDelivery(id: String, pressedAt: Date, acceptedAt: Date, work: BackgroundWork) {
        RelayClient.call("GET", "/api/status/\(id)") { r in
            let status = r.body["status"] as? String ?? "unknown"
            let seconds = String(format: "%.1f", Date().timeIntervalSince(pressedAt))
            switch status {
            case "completed":
                self.log.add("Press \(self.short(id)): partner's bracelet played it (\(seconds) s)")
                self.lastDelivery = "\(self.short(id)): delivered in \(seconds) s"
                self.sendDelivery(id, status: 1)
                work.end()
            case "muted":
                self.log.add("Press \(self.short(id)): partner is muted")
                self.lastDelivery = "\(self.short(id)): partner muted"
                self.sendDelivery(id, status: 4)
                work.end()
            case "failed", "expired":
                self.log.add("Press \(self.short(id)): \(status)")
                self.lastDelivery = "\(self.short(id)): \(status)"
                self.sendDelivery(id, status: 2)
                work.end()
            default:
                if Date().timeIntervalSince(acceptedAt) < self.senderWindow {
                    DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                        self.trackDelivery(id: id, pressedAt: pressedAt, acceptedAt: acceptedAt, work: work)
                    }
                } else {
                    self.log.add("Press \(self.short(id)): unconfirmed after \(Int(self.senderWindow)) s")
                    self.lastDelivery = "\(self.short(id)): unconfirmed"
                    self.rememberUnconfirmed(id)
                    self.sendDelivery(id, status: 3)
                    work.end()
                }
            }
        }
    }

    // MARK: - Receiving

    func fetchPending() {
        guard RelaySettings.isPaired else {
            log.add("Heartbeat alert seen, but the app is not paired with the server")
            return
        }
        if receiveWork == nil { receiveWork = BackgroundWork("tether-receive") }
        let started = Date()
        RelayClient.call("GET", "/api/pending") { r in
            guard r.ok, let events = r.body["events"] as? [[String: Any]] else {
                self.log.add("Pending check failed: \(r.error ?? "HTTP \(r.httpStatus)")")
                self.finishReceiving()
                return
            }
            let ms = Int(Date().timeIntervalSince(started) * 1000)
            if events.isEmpty {
                self.log.add("Pending check (\(ms) ms): nothing live")
                self.finishReceiving()
                return
            }
            for event in events {
                guard let id = event["id"] as? String, let idBytes = Relay.bytes(fromHex: id) else { continue }
                let pattern = UInt8(clamping: event["pattern"] as? Int ?? 1)
                let remaining = UInt16(clamping: max(0, event["remainingMs"] as? Int ?? 0))
                // Events live 30 s on the server, so this is how long the alert took to get here.
                let age = String(format: "%.1f", Double(30_000 - Int(remaining)) / 1000)
                self.log.add("Heartbeat \(self.short(id)) fetched in \(ms) ms, \(age) s after the server got it: playing")
                self.awaitingResults.insert(id)
                BraceletLink.shared.send([BraceletLink.commandPlay] + idBytes +
                                         [pattern, UInt8(remaining & 0xFF), UInt8(remaining >> 8)],
                                         label: "Play")
            }
            // Don't hold the background time forever if a result never comes back.
            DispatchQueue.main.asyncAfter(deadline: .now() + 8) {
                if !self.awaitingResults.isEmpty {
                    self.log.add("No playback result for \(self.awaitingResults.count) heartbeat(s)")
                    self.awaitingResults.removeAll()
                    self.finishReceiving()
                }
            }
        }
    }

    func reportResult(id: String, outcome: UInt8) {
        let names: [UInt8: String] = [1: "completed", 2: "muted", 3: "expired", 4: "duplicate"]
        guard let result = names[outcome] else { return }
        log.add("Heartbeat \(short(id)): bracelet says \(result)")
        RelayClient.call("POST", "/api/receipts", body: ["id": id, "result": result]) { r in
            if !r.ok {
                self.log.add("Receipt for \(self.short(id)) failed: \(r.error ?? "HTTP \(r.httpStatus)")")
            }
            self.awaitingResults.remove(id)
            if self.awaitingResults.isEmpty { self.finishReceiving() }
        }
    }

    private func finishReceiving() {
        receiveWork?.end()
        receiveWork = nil
    }

    // MARK: - Late outcomes

    private func rememberUnconfirmed(_ id: String) {
        var ids = UserDefaults.standard.stringArray(forKey: unconfirmedKey) ?? []
        ids.append(id)
        UserDefaults.standard.set(Array(ids.suffix(10)), forKey: unconfirmedKey)
    }

    /// On a later wake, look up how unconfirmed sends ended. History only: never blinks.
    func reconcile() {
        guard RelaySettings.isPaired else { return }
        let ids = UserDefaults.standard.stringArray(forKey: unconfirmedKey) ?? []
        for id in ids {
            RelayClient.call("GET", "/api/status/\(id)") { r in
                guard let status = r.body["status"] as? String else { return }
                if status != "pending" {
                    self.log.add("Earlier press \(self.short(id)) ended as: \(status)")
                    var left = UserDefaults.standard.stringArray(forKey: self.unconfirmedKey) ?? []
                    left.removeAll { $0 == id }
                    UserDefaults.standard.set(left, forKey: self.unconfirmedKey)
                }
            }
        }
    }

    // MARK: - Pairing

    func pair(code: String, completion: @escaping (String) -> Void) {
        let clean = code.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        RelayClient.call("POST", "/api/redeem", body: ["code": clean], authorized: false) { r in
            if r.ok, let device = r.body["deviceId"] as? String, let token = r.body["token"] as? String {
                RelaySettings.token = token
                RelaySettings.deviceId = device
                self.log.add("Paired with the server as bracelet \(device)")
                completion("Paired as \(device)")
            } else {
                completion(r.httpStatus == 403 ? "Wrong or expired code" : (r.error ?? "Pairing failed"))
            }
        }
    }

    func forgetPairing() {
        RelaySettings.token = nil
        RelaySettings.deviceId = ""
        log.add("Server pairing removed from this phone")
    }
}
