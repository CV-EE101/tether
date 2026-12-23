import Foundation
import Security
import UIKit

/// Device credential storage. The token stays in the Keychain, readable after the first
/// unlock so the app can use it while the phone is locked, and never leaves this device.
enum Keychain {
    private static let service = "io.tether.companion"

    static func set(_ value: String, for key: String) {
        let base: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: key,
        ]
        SecItemDelete(base as CFDictionary)
        var add = base
        add[kSecValueData as String] = Data(value.utf8)
        add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        SecItemAdd(add as CFDictionary, nil)
    }

    static func get(_ key: String) -> String? {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: key,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var out: AnyObject?
        guard SecItemCopyMatching(query as CFDictionary, &out) == errSecSuccess,
              let data = out as? Data else { return nil }
        return String(data: data, encoding: .utf8)
    }

    static func delete(_ key: String) {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: key,
        ]
        SecItemDelete(query as CFDictionary)
    }
}

enum RelaySettings {
    /// This project's relay. Used when nothing has been saved yet, so a fresh install
    /// only needs a pairing code.
    static let defaultServerURL = "https://tether-test.colejvalenti04.workers.dev"

    // Pairing details live in the Keychain, which normally survives reinstalling the app
    // (when iOS sees it as the same app). UserDefaults does not.
    static var serverURL: String {
        get { Keychain.get("serverURL") ?? UserDefaults.standard.string(forKey: "serverURL") ?? defaultServerURL }
        set { Keychain.set(newValue, for: "serverURL") }
    }

    static var deviceId: String {
        get { Keychain.get("deviceId") ?? UserDefaults.standard.string(forKey: "deviceId") ?? "" }
        set {
            if newValue.isEmpty { Keychain.delete("deviceId") } else { Keychain.set(newValue, for: "deviceId") }
            UserDefaults.standard.removeObject(forKey: "deviceId")
        }
    }

    static var token: String? {
        get { Keychain.get("deviceToken") }
        set {
            if let value = newValue { Keychain.set(value, for: "deviceToken") } else { Keychain.delete("deviceToken") }
        }
    }

    static var isPaired: Bool { !deviceId.isEmpty && token != nil }

    static func baseURL() -> String? {
        var base = serverURL.trimmingCharacters(in: .whitespacesAndNewlines)
        while base.hasSuffix("/") { base.removeLast() }
        guard base.hasPrefix("https://"), URL(string: base) != nil else { return nil }
        return base
    }
}

struct RelayResponse {
    let httpStatus: Int        // 0 when the request did not complete
    let body: [String: Any]
    let error: String?

    var ok: Bool { (200..<300).contains(httpStatus) }
}

enum RelayClient {
    /// Calls the relay. The completion always runs on the main queue.
    static func call(_ method: String, _ path: String, body: [String: Any]? = nil, authorized: Bool = true,
                     timing: ((String) -> Void)? = nil,
                     completion: @escaping (RelayResponse) -> Void) {
        guard let base = RelaySettings.baseURL(), let url = URL(string: base + path) else {
            completion(RelayResponse(httpStatus: 0, body: [:], error: "server URL not set"))
            return
        }
        var request = URLRequest(url: url, timeoutInterval: 10)
        request.httpMethod = method
        if authorized {
            guard let token = RelaySettings.token else {
                completion(RelayResponse(httpStatus: 0, body: [:], error: "not paired"))
                return
            }
            request.setValue("Bearer " + token, forHTTPHeaderField: "authorization")
        }
        if let body = body {
            request.setValue("application/json", forHTTPHeaderField: "content-type")
            request.httpBody = try? JSONSerialization.data(withJSONObject: body)
        }
        let task = URLSession.shared.dataTask(with: request) { data, response, error in
            let status = (response as? HTTPURLResponse)?.statusCode ?? 0
            var parsed: [String: Any] = [:]
            if let data = data, let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                parsed = object
            }
            let message = error?.localizedDescription ?? (parsed["error"] as? String)
            DispatchQueue.main.async {
                completion(RelayResponse(httpStatus: status, body: parsed, error: message))
            }
        }
        if let timing = timing { task.delegate = RequestTiming(report: timing) }
        task.resume()
    }
}

/// Splits one request's time into its network steps, to show where a slow send goes.
final class RequestTiming: NSObject, URLSessionTaskDelegate {
    private let report: (String) -> Void

    init(report: @escaping (String) -> Void) {
        self.report = report
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didFinishCollecting metrics: URLSessionTaskMetrics) {
        guard let t = metrics.transactionMetrics.last else { return }
        func ms(_ from: Date?, _ to: Date?) -> String {
            guard let from = from, let to = to else { return "-" }
            return String(Int(to.timeIntervalSince(from) * 1000))
        }
        var parts = [t.isReusedConnection ? "reused connection" : "new connection",
                     t.isCellular ? "cellular" : "Wi-Fi or other"]
        parts.append("before start \(ms(metrics.taskInterval.start, t.domainLookupStartDate ?? t.requestStartDate))")
        parts.append("DNS \(ms(t.domainLookupStartDate, t.domainLookupEndDate))")
        parts.append("connect \(ms(t.connectStartDate, t.connectEndDate))")
        parts.append("server \(ms(t.requestEndDate, t.responseStartDate))")
        parts.append("total \(Int(metrics.taskInterval.duration * 1000)) ms")
        if metrics.transactionMetrics.count > 1 { parts.append("\(metrics.transactionMetrics.count) attempts") }
        let line = parts.joined(separator: ", ")
        DispatchQueue.main.async { self.report(line) }
    }
}

/// Keeps the app running briefly in the background while one piece of relay work finishes.
final class BackgroundWork {
    private var task: UIBackgroundTaskIdentifier = .invalid

    init(_ name: String) {
        task = UIApplication.shared.beginBackgroundTask(withName: name) { [weak self] in
            self?.end()
        }
    }

    func end() {
        if task != .invalid {
            UIApplication.shared.endBackgroundTask(task)
            task = .invalid
        }
    }
}
