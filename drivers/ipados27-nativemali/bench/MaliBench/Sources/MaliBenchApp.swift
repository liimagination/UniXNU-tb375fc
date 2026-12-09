import SwiftUI

@main
struct MaliBenchApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
                .preferredColorScheme(.dark)
        }
    }
}

struct ContentView: View {
    @StateObject private var engine = BenchEngine()
    @State private var didAutoStart = false

    private let columns = [
        GridItem(.adaptive(minimum: 340), spacing: 14)
    ]

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 18) {
                    headerCard
                    if let err = engine.errorMessage {
                        Text(err)
                            .font(.callout.monospaced())
                            .foregroundStyle(.red)
                            .padding(12)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .background(Color.red.opacity(0.14), in: RoundedRectangle(cornerRadius: 12))
                    }
                    LazyVGrid(columns: columns, spacing: 14) {
                        ForEach(engine.results) { item in
                            resultCard(item)
                        }
                    }
                    if !engine.uploadStatus.isEmpty {
                        Text(engine.uploadStatus)
                            .font(.caption.monospaced())
                            .foregroundStyle(.secondary)
                            .padding(.top, 4)
                    }
                }
                .padding(20)
            }
            .background(Color(red: 0.06, green: 0.07, blue: 0.09))
            .navigationTitle("MaliBench · NativeMetal")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Button(action: { engine.runAll() }) {
                        Label(engine.isRunning ? "Running..." : "Re-Run Suite", systemImage: "play.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(engine.isRunning)
                }
            }
        }
        .onAppear {
            if !didAutoStart {
                didAutoStart = true
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.6) {
                    engine.runAll()
                }
            }
        }
    }

    private var headerCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text(engine.gpuName)
                        .font(.title2.bold())
                    Text("TB375FC · Mali-G615 MC5 @ 1319 MHz · LPDDR5X-8533 (68.2 GB/s) · 2944x1840 @ 120 Hz")
                        .font(.caption.monospaced())
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Text(engine.currentStage)
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(engine.isRunning ? .cyan : .green)
            }
            ProgressView(value: engine.progress)
                .tint(.cyan)
        }
        .padding(16)
        .background(Color(red: 0.11, green: 0.13, blue: 0.17), in: RoundedRectangle(cornerRadius: 16))
    }

    private func resultCard(_ item: BenchResultItem) -> some View {
        let pct = item.parityPercent
        let barColor: Color = pct >= 80 ? .green : (pct >= 50 ? .orange : .red)
        return VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("\(item.id) · \(item.title)")
                    .font(.headline)
                Spacer()
                Text(item.status)
                    .font(.caption2.bold().monospaced())
                    .padding(.horizontal, 8)
                    .padding(.vertical, 3)
                    .background((item.status == "OK" ? Color.green : Color.red).opacity(0.22), in: Capsule())
                    .foregroundStyle(item.status == "OK" ? .green : .red)
            }
            HStack(alignment: .firstTextBaseline, spacing: 6) {
                Text(String(format: "%.2f", item.value))
                    .font(.system(size: 32, weight: .bold, design: .rounded))
                    .foregroundStyle(.white)
                Text(item.unit)
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(.secondary)
                Spacer()
                Text(String(format: "%.0f%% vs ref", pct))
                    .font(.subheadline.bold().monospaced())
                    .foregroundStyle(barColor)
            }
            GeometryReader { geo in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.white.opacity(0.1))
                    Capsule().fill(barColor).frame(width: min(geo.size.width, geo.size.width * CGFloat(min(pct, 120.0) / 100.0)))
                }
            }
            .frame(height: 6)
            HStack {
                Text(item.androidRefLabel)
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
                Spacer()
                Text(item.detail)
                    .font(.caption.monospaced())
                    .foregroundStyle(.gray)
                    .lineLimit(1)
            }
        }
        .padding(14)
        .background(Color(red: 0.11, green: 0.13, blue: 0.17), in: RoundedRectangle(cornerRadius: 14))
    }
}
