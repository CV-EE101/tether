import Foundation

struct LogEntry: Codable, Identifiable {
    var id = UUID()
    var date: Date
    var text: String
}

/// A small on-device log, newest first, kept across launches. It never stores
/// notification text or anything typed by the user: only link and press events.
final class EventLog: ObservableObject {
    static let shared = EventLog()

    @Published private(set) var entries: [LogEntry] = []
    private let fileURL: URL
    private let maxEntries = 200

    private init() {
        let dir = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        fileURL = dir.appendingPathComponent("tether-log.json")
        if let data = try? Data(contentsOf: fileURL),
           let saved = try? JSONDecoder().decode([LogEntry].self, from: data) {
            entries = saved
        }
    }

    func add(_ text: String) {
        let entry = LogEntry(date: Date(), text: text)
        if Thread.isMainThread {
            insert(entry)
        } else {
            DispatchQueue.main.async { self.insert(entry) }
        }
    }

    func clear() {
        entries = []
        try? FileManager.default.removeItem(at: fileURL)
    }

    private func insert(_ entry: LogEntry) {
        entries.insert(entry, at: 0)
        if entries.count > maxEntries {
            entries.removeLast(entries.count - maxEntries)
        }
        if let data = try? JSONEncoder().encode(entries) {
            try? data.write(to: fileURL, options: .atomic)
        }
    }
}
