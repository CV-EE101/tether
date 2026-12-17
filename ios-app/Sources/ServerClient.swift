import Foundation

/// Where the press test reports to. Test-only: the token is kept in UserDefaults for now
/// and moves to the Keychain before the app is used for real.
enum ServerSettings {
    static var url: String {
        get { UserDefaults.standard.string(forKey: "serverURL") ?? "" }
        set { UserDefaults.standard.set(newValue, forKey: "serverURL") }
    }

    static var token: String {
        get { UserDefaults.standard.string(forKey: "appToken") ?? "" }
        set { UserDefaults.standard.set(newValue, forKey: "appToken") }
    }
}

enum ServerClient {
    /// Reports one received press to the Worker. Calls back with a short result line.
    static func logPress(seq: Int, boardUptimeMs: Int, receivedAt: Date, appState: String,
                         completion: @escaping (String) -> Void) {
        var base = ServerSettings.url.trimmingCharacters(in: .whitespacesAndNewlines)
        while base.hasSuffix("/") { base.removeLast() }
        let token = ServerSettings.token.trimmingCharacters(in: .whitespacesAndNewlines)

        guard !base.isEmpty, !token.isEmpty,
              let url = URL(string: base + "/api/press-test"),
              url.scheme == "https" else {
            completion("server not set up; skipped")
            return
        }

        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        let body: [String: Any] = [
            "seq": seq,
            "boardUptimeMs": boardUptimeMs,
            "appReceivedAt": formatter.string(from: receivedAt),
            "appState": appState,
        ]

        var request = URLRequest(url: url, timeoutInterval: 15)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "content-type")
        request.setValue("Bearer " + token, forHTTPHeaderField: "authorization")
        request.httpBody = try? JSONSerialization.data(withJSONObject: body)

        let started = Date()
        URLSession.shared.dataTask(with: request) { _, response, error in
            let ms = Int(Date().timeIntervalSince(started) * 1000)
            if let error = error {
                completion("server error: \(error.localizedDescription)")
            } else if let http = response as? HTTPURLResponse {
                completion("server HTTP \(http.statusCode) in \(ms) ms")
            } else {
                completion("server gave no response")
            }
        }.resume()
    }
}
