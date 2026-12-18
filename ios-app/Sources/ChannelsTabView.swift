import SwiftUI

private struct ChannelRow: Identifiable {
    let node: TSChannelNode
    let depth: Int
    var id: String { node.id }

    // TeamSpeak's order is the preceding sibling ID, not an array index.
    static func flatten(_ nodes: [TSChannelNode]) -> [ChannelRow] {
        let ids = Set(nodes.map(\.id))
        let groups = Dictionary(grouping: nodes) { ids.contains($0.parentID) ? $0.parentID : "0" }
        var children = [String: [TSChannelNode]]()
        for (parent, siblings) in groups {
            let next = Dictionary(grouping: siblings, by: \.order)
            var ordered = [TSChannelNode]()
            var used = Set<String>()
            for head in (next[0] ?? []) + siblings {
                var cursor: TSChannelNode? = head
                while let item = cursor, used.insert(item.id).inserted {
                    ordered.append(item)
                    cursor = UInt64(item.id).flatMap { next[$0]?.first }
                }
            }
            children[parent] = ordered
        }
        var result = [ChannelRow]()
        var seen = Set<String>()
        // Keep orphaned channels visible and tolerate cyclic snapshots.
        for root in (children["0"] ?? []) + nodes where !seen.contains(root.id) {
            var stack = [ChannelRow(node: root, depth: 0)]
            while let row = stack.popLast() {
                guard seen.insert(row.id).inserted else { continue }
                result.append(row)
                for child in (children[row.id] ?? []).reversed() {
                    stack.append(ChannelRow(node: child, depth: row.depth + 1))
                }
            }
        }
        return result
    }
}

@MainActor
struct ChannelsTabView: View {
    @ObservedObject var engine: EngineManager
    @EnvironmentObject private var navigation: ClientNavigation
    @Environment(\.scenePhase) private var phase
    @State private var revealed = false
    @State private var switching = false
    @State private var editing = false

    private var address: String { engine.settings.serverAddress }
    private var nickname: String {
        engine.currentChannel?.clients.first { $0.id == engine.serverTree.selfClientID }?.nickname
            ?? engine.settings.nickname
    }
    private var title: String {
        let name = engine.serverTree.serverName
        let host = URLComponents(string: "ts3server://" + address)?.host ?? address
        let alias = engine.bookmarks.first { $0.address == address }?.name ?? ""
        return [name, alias].first {
            !$0.isEmpty && (host.isEmpty || !$0.localizedCaseInsensitiveContains(host))
        } ?? "TeamSpeak 6"
    }
    private var streams: [TSStreamNode] {
        engine.serverTree.streams.filter {
            $0.channelID == engine.currentChannelID && $0.publisherID != engine.serverTree.selfClientID
        }
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 12) {
                    header
                    ForEach(streams) { stream in
                        HStack {
                            Image(systemName: "play.rectangle.fill").foregroundStyle(.green)
                            Text("\(stream.publisherName) 正在共享").font(.subheadline.bold()).lineLimit(1)
                            Spacer()
                            Button("观看") { navigation.watch(stream, using: engine) }
                                .buttonStyle(.borderedProminent).disabled(!engine.canWatch(stream))
                        }
                        .padding(12).background(.green.opacity(0.1), in: RoundedRectangle(cornerRadius: 16))
                    }
                    if engine.serverTree.channels.isEmpty {
                        emptyState
                    } else {
                        if engine.status.publishing {
                            Text("切换频道将停止当前共享。").font(.footnote).foregroundStyle(.orange)
                        }
                        ForEach(ChannelRow.flatten(engine.serverTree.channels)) { row in
                            channel(row.node).padding(.leading, CGFloat(min(row.depth, 6)) * 12)
                        }
                    }
                }.padding()
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle("频道")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    if engine.busy { ProgressView() }
                    else if engine.status.connected {
                        Button(action: engine.refreshChannels) { Label("刷新", systemImage: "arrow.clockwise") }
                    }
                }
            }
            .sheet(isPresented: $switching) {
                NavigationStack { BookmarkList(engine: engine, quick: true) }
            }
            .sheet(isPresented: $editing) { ConnectionEditor(engine: engine, mode: .current) }
            .onChange(of: address) { _ in revealed = false }
            .onChange(of: phase) { if $0 != .active { revealed = false } }
            .onDisappear { revealed = false }
        }
    }

    private var header: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack(spacing: 12) {
                Image(systemName: "headphones").font(.title2.bold()).foregroundStyle(.white)
                    .frame(width: 48, height: 48).background(.teal.gradient, in: RoundedRectangle(cornerRadius: 15))
                VStack(alignment: .leading, spacing: 5) {
                    Text(title).font(.headline).lineLimit(1)
                    Text(engine.status.connected ? "已连接 · \(nickname)" :
                            engine.running ? "正在接收画面" : "未连接")
                        .font(.caption).foregroundStyle(engine.status.connected ? Color.green : Color.secondary)
                }
                Spacer()
                Button { switching = true } label: { Label("切换书签", systemImage: "bookmark.fill") }
                    .labelStyle(.iconOnly).buttonStyle(.bordered).disabled(engine.busy)
            }
            HStack {
                Image(systemName: "network")
                Text(address.isEmpty ? "未配置服务器" : revealed ? address : "••••••••••")
                    .lineLimit(1).privacySensitive()
                Spacer()
                if !address.isEmpty {
                    Button { revealed.toggle() } label: {
                        Image(systemName: revealed ? "eye.slash" : "eye")
                            .frame(width: 40, height: 36)
                    }.accessibilityLabel(revealed ? "隐藏地址" : "显示地址")
                }
            }
            .font(.subheadline).foregroundStyle(.secondary)
            HStack {
                Button {
                    if engine.running { engine.disconnect() }
                    else if address.isEmpty { editing = true }
                    else { engine.connect() }
                } label: {
                    Text(engine.running ? "断开连接" : address.isEmpty ? "配置服务器" : "连接 TS6")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent).tint(engine.running ? Color.red : Color.teal)
                Button { editing = true } label: { Label("编辑连接", systemImage: "slider.horizontal.3") }
                    .labelStyle(.iconOnly).buttonStyle(.bordered).disabled(engine.running)
            }.controlSize(.large).disabled(engine.busy)
        }
        .padding(18)
        .background(.thinMaterial, in: RoundedRectangle(cornerRadius: 22))
        .background(LinearGradient(colors: [.teal.opacity(0.22), .blue.opacity(0.05)],
                                   startPoint: .topLeading, endPoint: .bottomTrailing),
                    in: RoundedRectangle(cornerRadius: 22))
    }

    private var emptyState: some View {
        VStack(spacing: 12) {
            Image(systemName: "person.3.fill").font(.largeTitle).foregroundStyle(.teal)
            Text(engine.status.connected ? "正在获取频道" : "连接服务器后查看频道和成员").font(.subheadline)
            if !engine.status.connected {
                Button("前往屏幕共享") { navigation.tab = .share }
            }
        }.frame(maxWidth: .infinity).padding(.vertical, 44)
    }

    private func channel(_ node: TSChannelNode) -> some View {
        let current = node.id == engine.currentChannelID
        return VStack(alignment: .leading, spacing: 0) {
            Button {
                if !current { engine.moveToChannel(id: node.id) }
            } label: {
                HStack {
                    Image(systemName: current ? "speaker.wave.2.fill" : "number")
                    Text(node.name).font(.headline)
                    Spacer()
                    if current { Text("当前").font(.caption.bold()) }
                    Text("\(node.clients.count)").monospacedDigit().font(.caption)
                }
                .padding(12).contentShape(Rectangle())
                .foregroundStyle(current ? Color.teal : Color.primary)
                .background(current ? Color.teal.opacity(0.12) : Color.clear)
            }.buttonStyle(.plain).disabled(engine.busy || !engine.status.connected)
            ForEach(node.clients) { member in memberRow(member) }
        }
        .background(Color(uiColor: .secondarySystemGroupedBackground))
        .clipShape(RoundedRectangle(cornerRadius: 15))
    }

    private func memberRow(_ member: TSClientNode) -> some View {
        let me = member.id == engine.serverTree.selfClientID
        let stream = engine.serverTree.streams.first { $0.publisherID == member.id }
        return HStack(spacing: 7) {
            Text(String(member.nickname.prefix(1))).font(.caption.bold())
                .frame(width: 28, height: 28).background(.teal.opacity(0.12), in: Circle())
                .overlay(Circle().stroke(member.talking ? Color.green : Color.clear, lineWidth: 2))
            Text(member.nickname).lineLimit(1).font(.subheadline)
            if me { Text("我").foregroundStyle(.teal) }
            if member.inputMuted { Image(systemName: "mic.slash.fill").accessibilityLabel("已静音") }
            if member.outputMuted { Image(systemName: "speaker.slash.fill").accessibilityLabel("已关闭扬声器") }
            if member.away { Image(systemName: "moon.fill").accessibilityLabel("离开") }
            Spacer(minLength: 0)
            if member.streaming || stream != nil {
                Button {
                    if me { navigation.tab = .share }
                    else if let stream { navigation.watch(stream, using: engine) }
                } label: {
                    Text("屏幕共享").bold().padding(.horizontal, 8).padding(.vertical, 6)
                        .foregroundStyle(.green).background(.green.opacity(0.12), in: Capsule())
                }
                .disabled(!me && !(stream.map { engine.canWatch($0) } ?? false))
            }
        }
        .font(.caption).padding(.vertical, 8).padding(.horizontal, 12)
        .contentShape(Rectangle())
        .contextMenu {
            if !me {
                Button { navigation.chat(with: member) } label: { Label("私聊", systemImage: "bubble.left") }
                Button { engine.pokeClient(clientID: member.id, message: "戳了你一下") } label: {
                    Label("戳一下", systemImage: "hand.point.right")
                }.disabled(engine.busy)
                if let stream {
                    Button { navigation.watch(stream, using: engine) } label: {
                        Label("观看直播", systemImage: "play.rectangle")
                    }.disabled(!engine.canWatch(stream))
                }
            }
        }
    }
}
