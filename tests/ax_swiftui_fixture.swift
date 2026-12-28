// SwiftUI controls for hand-run accessibility-action checks (md-m5um).
// Not built by meson; build and run from a shell:
//   swiftc -parse-as-library -o ax_swiftui_fixture tests/ax_swiftui_fixture.swift
// The process exits on SIGTERM; it reads nothing from stdin.
//   ./ax_swiftui_fixture TAG > events.log
// Window "Metadesk SwiftUI fixture TAG": a sidebar List with selection, a
// Button and a TextField. Effects are printed on stdout like the AppKit
// fixture ("SELECT Drafts", "PRESS 1", "TEXT hello").
import SwiftUI

func say(_ line: String) {
    print(line)
    fflush(stdout)
}

struct FixtureView: View {
    @State private var selection: String?
    @State private var text = ""
    @State private var presses = 0
    let items = ["Inbox", "Drafts", "Sent"]

    var body: some View {
        NavigationSplitView {
            List(items, id: \.self, selection: $selection) { item in
                Label(item, systemImage: "tray")
            }
            .navigationTitle("Fixture sidebar")
            .onChange(of: selection) { _, value in
                if let value { say("SELECT \(value)") }
            }
        } detail: {
            VStack(spacing: 16) {
                Button("SwiftUI press") {
                    presses += 1
                    say("PRESS \(presses)")
                }
                TextField("SwiftUI field", text: $text)
                    .frame(width: 260)
                    .onChange(of: text) { _, value in say("TEXT \(value)") }
            }
            .padding()
        }
    }
}

// The SwiftUI App lifecycle opens no window for a bare executable (no
// bundle) on recent macOS, so an AppKit window hosts the SwiftUI view.
@main
enum FixtureMain {
    static func main() {
        let tag = CommandLine.arguments.dropFirst().first ?? "manual"
        let app = NSApplication.shared
        app.setActivationPolicy(.regular)
        let window = NSWindow(contentRect: NSRect(x: 160, y: 200, width: 560, height: 320),
                              styleMask: [.titled, .closable, .resizable],
                              backing: .buffered, defer: false)
        window.title = "Metadesk SwiftUI fixture \(tag)"
        window.isReleasedWhenClosed = false
        window.contentView = NSHostingView(rootView: FixtureView().frame(minWidth: 520, minHeight: 300))
        window.makeKeyAndOrderFront(nil)
        DispatchQueue.main.async { say("READY \(getpid())") }
        app.run()
    }
}
