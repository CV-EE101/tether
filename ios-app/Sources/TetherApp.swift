import SwiftUI

@main
struct TetherApp: App {
    init() {
        // Create the Bluetooth link at every launch, including when iOS relaunches the app
        // in the background, so the system can hand back the restored bracelet connection.
        _ = BraceletLink.shared
        ExpiryWatch.shared.scheduleReminder()
    }

    var body: some Scene {
        WindowGroup {
            ContentView()
        }
    }
}
