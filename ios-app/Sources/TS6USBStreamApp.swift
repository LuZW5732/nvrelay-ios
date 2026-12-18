import SwiftUI

#if compiler(<5.9)
#error("Use Swift 5.9 or newer (Xcode 15+)")
#endif

@main
@MainActor
struct TS6USBStreamApp: App {
    @StateObject private var engine = EngineManager()

    var body: some Scene {
        WindowGroup {
            ContentView(engine: engine)
        }
    }
}
