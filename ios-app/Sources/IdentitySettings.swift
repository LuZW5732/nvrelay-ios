import SwiftUI
import UIKit
import UniformTypeIdentifiers

@MainActor
struct IdentitySettings: View {
    @ObservedObject var engine: EngineManager
    @Environment(\.scenePhase) private var phase
    @State private var input = ""
    @State private var confirmImport = false
    @State private var working = false
    @State private var feedback = ""
    @State private var share: IdentityExport?

    var body: some View {
        Form {
            Section {
                Label("身份密钥可用于登录你的身份。请仅在可信设备上备份，不要发到聊天或公开渠道。", systemImage: "lock.shield")
                    .font(.callout).foregroundStyle(.orange)
            }
            Section {
                Button { export(copy: true) } label: {
                    Label("复制身份文本", systemImage: "doc.on.doc")
                }
                Button { export(copy: false) } label: {
                    Label("分享身份文本", systemImage: "square.and.arrow.up")
                }
            } header: {
                Text("导出身份")
            } footer: {
                Text("复制内容仅限本机，60 秒后过期。分享前请核对接收方。")
            }.disabled(engine.busy || working)
            Section {
                SecureField("粘贴身份密钥", text: $input)
                    .textInputAutocapitalization(.never).autocorrectionDisabled().privacySensitive()
                Button("导入身份", role: .destructive) { confirmImport = true }
                    .disabled(input.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            } header: {
                Text("导入身份")
            } footer: {
                Text(engine.running ? "请先断开连接。" : "导入前请备份当前身份。")
            }.disabled(engine.running || engine.busy || working)
            if working { ProgressView() }
            if !feedback.isEmpty { Text(feedback).font(.callout) }
        }
        .navigationTitle("身份密钥")
        .confirmationDialog("导入后将替换本机身份并清空私聊记录。", isPresented: $confirmImport,
                            titleVisibility: .visible) {
            Button("确认覆盖", role: .destructive, action: replace)
            Button("取消", role: .cancel) {}
        }
        .sheet(item: $share) { item in IdentityShareSheet(text: item.text) }
        .onDisappear { input = "" }
        .onChange(of: phase) { if $0 == .background { input = "" } }
    }

    private func export(copy: Bool) {
        working = true
        feedback = ""
        Task {
            defer { working = false }
            do {
                let value = try await engine.exportIdentity()
                guard !value.isEmpty, phase == .active else { return }
                if copy {
                    UIPasteboard.general.setItems([[UTType.utf8PlainText.identifier: value]],
                        options: [.localOnly: true, .expirationDate: Date().addingTimeInterval(60)])
                    feedback = "身份文本已复制，60 秒内有效。"
                } else {
                    share = IdentityExport(text: value)
                }
            } catch { feedback = "导出失败。请检查本机是否已有可用身份。" }
        }
    }

    private func replace() {
        let value = input.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !value.isEmpty, !engine.running else { return }
        input = ""
        working = true
        Task {
            defer { working = false }
            do {
                try await engine.importIdentity(value)
                feedback = "已导入身份，下次连接时生效。"
            } catch { feedback = "导入失败，请检查身份格式和连接状态。" }
        }
    }
}

private struct IdentityExport: Identifiable {
    let id = UUID()
    let text: String
}

private struct IdentityShareSheet: UIViewControllerRepresentable {
    let text: String
    func makeUIViewController(context: Context) -> UIActivityViewController {
        UIActivityViewController(activityItems: [text], applicationActivities: nil)
    }
    func updateUIViewController(_ controller: UIActivityViewController, context: Context) {}
}
