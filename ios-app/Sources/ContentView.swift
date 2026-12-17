import SwiftUI

struct ContentView: View {
    @ObservedObject private var link = BraceletLink.shared
    @ObservedObject private var log = EventLog.shared
    @State private var serverURL = ServerSettings.url
    @State private var token = ServerSettings.token
    @State private var saved = false

    var body: some View {
        NavigationStack {
            List {
                Section("Bracelet") {
                    row("Bluetooth", link.bluetoothState)
                    row("Link", link.linkState)
                    row("Double press", link.subscribed ? "Live" : "Not listening")
                    row("Last press", link.lastPress)
                    Button("Reconnect") { link.reconnect() }
                    Button("Test flash on bracelet") { link.testFlash() }
                }

                Section("App expiry") {
                    Text(ExpiryWatch.shared.summary)
                }

                Section("Server (press test)") {
                    TextField("https://tether-test.example.workers.dev", text: $serverURL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                        .keyboardType(.URL)
                    SecureField("App token", text: $token)
                        .textInputAutocapitalization(.characters)
                        .autocorrectionDisabled()
                    Button(saved ? "Saved" : "Save") {
                        ServerSettings.url = serverURL
                        ServerSettings.token = token
                        saved = true
                    }
                }

                Section {
                    ForEach(log.entries) { entry in
                        VStack(alignment: .leading, spacing: 2) {
                            Text(entry.text).font(.callout)
                            Text(entry.date.formatted(date: .omitted, time: .standard))
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                } header: {
                    HStack {
                        Text("Log")
                        Spacer()
                        Button("Clear") { log.clear() }.font(.caption)
                    }
                }
            }
            .navigationTitle("Tether")
            .onChange(of: serverURL) { _, _ in saved = false }
            .onChange(of: token) { _, _ in saved = false }
        }
    }

    private func row(_ label: String, _ value: String) -> some View {
        HStack {
            Text(label)
            Spacer()
            Text(value)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.trailing)
        }
    }
}
