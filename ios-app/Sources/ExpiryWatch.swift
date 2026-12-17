import Foundation
import UserNotifications

/// Reads when this sideloaded build stops opening (free signing lasts 7 days) and
/// schedules a reminder two days before.
final class ExpiryWatch {
    static let shared = ExpiryWatch()

    let expiry: Date?

    private init() {
        expiry = ExpiryWatch.readExpiry()
    }

    var summary: String {
        guard let expiry = expiry else { return "Unknown (no signing profile found)" }
        let seconds = expiry.timeIntervalSinceNow
        if seconds <= 0 { return "Expired" }
        let days = Int(seconds / 86_400)
        let hours = Int(seconds.truncatingRemainder(dividingBy: 86_400) / 3_600)
        let formatter = DateFormatter()
        formatter.dateStyle = .medium
        formatter.timeStyle = .short
        return "\(days) d \(hours) h left (until \(formatter.string(from: expiry)))"
    }

    func scheduleReminder() {
        guard let expiry = expiry else { return }
        let fireDate = expiry.addingTimeInterval(-2 * 86_400)
        guard fireDate > Date() else { return }

        let center = UNUserNotificationCenter.current()
        center.requestAuthorization(options: [.alert, .sound]) { granted, _ in
            guard granted else { return }
            center.removePendingNotificationRequests(withIdentifiers: ["tether-expiry"])
            let content = UNMutableNotificationContent()
            content.title = "Renew Tether"
            content.body = "The Tether app stops opening in 2 days. Refresh or reinstall it so the bracelet keeps working."
            content.sound = .default
            let parts = Calendar.current.dateComponents([.year, .month, .day, .hour, .minute], from: fireDate)
            let trigger = UNCalendarNotificationTrigger(dateMatching: parts, repeats: false)
            center.add(UNNotificationRequest(identifier: "tether-expiry", content: content, trigger: trigger))
        }
    }

    /// The signing profile is a signed plist; its XML part holds ExpirationDate.
    private static func readExpiry() -> Date? {
        guard let url = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision"),
              let data = try? Data(contentsOf: url) else { return nil }
        let text = String(decoding: data, as: UTF8.self)
        guard let key = text.range(of: "<key>ExpirationDate</key>"),
              let open = text.range(of: "<date>", range: key.upperBound..<text.endIndex),
              let close = text.range(of: "</date>", range: open.upperBound..<text.endIndex) else { return nil }
        return ISO8601DateFormatter().date(from: String(text[open.upperBound..<close.lowerBound]))
    }
}
