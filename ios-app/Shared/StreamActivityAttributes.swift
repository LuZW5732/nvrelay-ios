import ActivityKit

@available(iOS 16.2, *)
struct StreamActivityAttributes: ActivityAttributes {
    struct ContentState: Codable, Hashable {
        var usbConnected: Bool
        var ts6Connected: Bool
        var publishing: Bool
        var viewers: Int
        var maxViewers: Int
        var fps: Int
        var width: Int
        var height: Int
    }

    var streamName: String
}
