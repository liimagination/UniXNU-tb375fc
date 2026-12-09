import Foundation
import Metal
import IOSurface
import QuartzCore
import simd

struct BenchResultItem: Identifiable, Codable {
    let id: String
    let title: String
    let category: String
    let value: Double
    let unit: String
    let androidRef: Double
    let androidRefLabel: String
    let higherIsBetter: Bool
    let cpuMs: Double
    let gpuMs: Double
    let detail: String
    let status: String

    var parityPercent: Double {
        guard androidRef > 0, value > 0 else { return 0 }
        return higherIsBetter ? (value / androidRef) * 100.0 : (androidRef / value) * 100.0
    }
}

struct BenchReport: Codable {
    let timestamp: String
    let gpuName: String
    let maxThreadsPerGroup: Int
    let osVersion: String
    let totalDurationSec: Double
    let compileMs: Double
    let items: [BenchResultItem]
}

struct ComputeParams {
    var iters: UInt32
    var pad0: UInt32 = 0
    var pad1: UInt32 = 0
    var pad2: UInt32 = 0
    var m1: SIMD4<Float>
    var k1: SIMD4<Float>
    var m2: SIMD4<Float>
    var k2: SIMD4<Float>
}

struct QuadUniforms {
    var rect: SIMD4<Float>
    var tint: SIMD4<Float>
    var params: SIMD4<Float>
}

struct MeshVertex {
    var pos: SIMD4<Float>
    var nrm: SIMD4<Float>
}

struct MeshUniforms {
    var mvp: simd_float4x4
    var lightDir: SIMD4<Float>
    var baseColor: SIMD4<Float>
}

@MainActor
final class BenchEngine: ObservableObject {
    @Published var isRunning = false
    @Published var currentStage = "Ready"
    @Published var progress: Double = 0
    @Published var results: [BenchResultItem] = []
    @Published var gpuName: String = "Initializing..."
    @Published var compileMs: Double = 0
    @Published var uploadStatus: String = ""
    @Published var errorMessage: String?

    private var device: MTLDevice?
    private var queue: MTLCommandQueue?

    init() {
        if let dev = MTLCreateSystemDefaultDevice() {
            self.device = dev
            self.queue = dev.makeCommandQueue()
            self.gpuName = dev.name
        } else {
            self.gpuName = "No MTLDevice!"
            self.errorMessage = "MTLCreateSystemDefaultDevice() returned nil"
        }
    }

    func runAll() {
        guard !isRunning else { return }
        guard let dev = device, let q = queue else {
            errorMessage = "Metal device unavailable"
            return
        }
        isRunning = true
        errorMessage = nil
        results = []
        progress = 0
        currentStage = "Compiling MSL shaders (B9)..."
        uploadStatus = ""

        Task.detached(priority: .userInitiated) {
            let tSuiteStart = CACurrentMediaTime()
            var items: [BenchResultItem] = []

            do {
                let tComp0 = CACurrentMediaTime()
                let lib = try Self.compileLibrarySync(dev: dev)
                let compileElapsedMs = (CACurrentMediaTime() - tComp0) * 1000.0
                await MainActor.run {
                    self.compileMs = compileElapsedMs
                    self.progress = 0.08
                }

                // Helper to publish each item live
                let publish: @Sendable (BenchResultItem, Double, String) async -> Void = { item, prog, nextStage in
                    await MainActor.run {
                        self.results.append(item)
                        self.progress = prog
                        self.currentStage = nextStage
                    }
                }

                // B0: CPU 1T FP32 + 21.6 MiB memcpy + dc cvac (exact Android parity!)
                await MainActor.run { self.currentStage = "B0: CPU FP32 / memcpy / dc cvac..." }
                let cpuItems = Self.runCpuCacheBench()
                for ci in cpuItems {
                    items.append(ci)
                    await publish(ci, 0.14, "B1: FP32 Compute ALU (GFLOPS)...")
                }

                // B1: FP32 Compute
                await MainActor.run { self.currentStage = "B1: FP32 Compute ALU (GFLOPS)..." }
                let b1 = Self.runFP32(dev: dev, q: q, lib: lib)
                items.append(b1)
                await publish(b1, 0.20, "B2: FP16 Compute ALU (GFLOPS)...")

                // B2: FP16 Compute
                let b2 = Self.runFP16(dev: dev, q: q, lib: lib)
                items.append(b2)
                await publish(b2, 0.32, "B3: LPDDR5X GPU Bandwidth (GB/s)...")

                // B3: Memory Bandwidth
                let b3 = Self.runMemBandwidth(dev: dev, q: q, lib: lib)
                items.append(b3)
                await publish(b3, 0.44, "B4a/B4b: 2944x1840 Fillrate (AFBC vs Linear)...")

                // B4a & B4b: Fillrate Private vs IOSurface Linear
                let (b4a, b4b) = Self.runFillrate(dev: dev, q: q, lib: lib)
                items.append(b4a)
                items.append(b4b)
                await publish(b4a, 0.52, "B4b: Linear IOSurface Fillrate...")
                await publish(b4b, 0.58, "B5: Stage Manager Glass Blur Replica...")

                // B5: Stage Manager Glass Blur Replica
                let b5 = Self.runStageManagerBlur(dev: dev, q: q, lib: lib)
                items.append(b5)
                await publish(b5, 0.70, "B6: Draw Call & CB Submit Overhead...")

                // B6a & B6b: Draw Call & CB Submit Overhead
                let (b6a, b6b) = Self.runDrawAndSubmitOverhead(dev: dev, q: q, lib: lib)
                items.append(b6a)
                items.append(b6b)
                await publish(b6a, 0.78, "B6b: CB Submit Latency...")
                await publish(b6b, 0.84, "B7: IOSurface 4-Core Cache Sync...")

                // B7: IOSurface Cache Sync
                let b7 = Self.runIOSurfaceSync(dev: dev, q: q, lib: lib)
                items.append(b7)
                await publish(b7, 0.92, "B8: 3D Lit Geometry (65K Tris + Depth)...")

                // B8: 3D Geometry Stress
                let b8 = Self.runGeometry3D(dev: dev, q: q, lib: lib)
                items.append(b8)
                await publish(b8, 0.98, "Uploading report...")

                // B9: Shader Compile item
                let b9 = BenchResultItem(
                    id: "B9",
                    title: "Shader Compile (8 Kernels)",
                    category: "Compiler",
                    value: compileElapsedMs,
                    unit: "ms",
                    androidRef: 40.0,
                    androidRefLabel: "Android ~40 ms",
                    higherIsBetter: false,
                    cpuMs: compileElapsedMs,
                    gpuMs: 0,
                    detail: "MTLCompiler req13 + air-to-valhall",
                    status: "OK"
                )
                items.append(b9)

                let totalSec = CACurrentMediaTime() - tSuiteStart
                let report = BenchReport(
                    timestamp: ISO8601DateFormatter().string(from: Date()),
                    gpuName: dev.name,
                    maxThreadsPerGroup: dev.maxThreadsPerThreadgroup.width,
                    osVersion: ProcessInfo.processInfo.operatingSystemVersionString,
                    totalDurationSec: totalSec,
                    compileMs: compileElapsedMs,
                    items: items
                )

                Self.saveLocal(report: report)
                let upMsg = await Self.uploadReport(report: report)

                await MainActor.run {
                    self.results.append(b9)
                    self.progress = 1.0
                    self.currentStage = String(format: "Done in %.1fs", totalSec)
                    self.uploadStatus = upMsg
                    self.isRunning = false
                }
            } catch {
                await MainActor.run {
                    self.errorMessage = "Benchmark error: \(error.localizedDescription)"
                    self.currentStage = "Failed"
                    self.isRunning = false
                }
            }
        }
    }

    private nonisolated static func runCpuCacheBench() -> [BenchResultItem] {
        var r = MaliBenchCpuResult()
        malibench_run_cpu_cache(&r)
        return [
            BenchResultItem(
                id: "C1",
                title: "CPU 1T FP32 (400M)",
                category: "CPU",
                value: r.cpu_fp32_gflops,
                unit: "GFLOPS",
                androidRef: 6.28,
                androidRefLabel: "Android 3.35GHz: 6.28 (63.7 ms)",
                higherIsBetter: true,
                cpuMs: r.cpu_fp32_ms,
                gpuMs: 0,
                detail: String(format: "%.2f ms (exact ARM64 fmadd)", r.cpu_fp32_ms),
                status: r.cpu_fp32_gflops > 0 ? "OK" : "FAIL"
            ),
            BenchResultItem(
                id: "C2",
                title: "CPU 1T 21.6MiB memcpy",
                category: "CPU",
                value: r.memcpy_gbps,
                unit: "GB/s",
                androidRef: 32.0,
                androidRefLabel: "Android: 32 GB/s (1.3 ms)",
                higherIsBetter: true,
                cpuMs: r.memcpy_ms,
                gpuMs: 0,
                detail: String(format: "%.2f ms/copy (R+W)", r.memcpy_ms),
                status: r.memcpy_gbps > 0 ? "OK" : "FAIL"
            ),
            BenchResultItem(
                id: "C3",
                title: "CPU 1T dc cvac (malloc)",
                category: "Cache",
                value: r.dcache_dirty_ms,
                unit: "ms",
                androidRef: 0.25,
                androidRefLabel: "Android: 0.23 CL / 0.25 DR ms",
                higherIsBetter: false,
                cpuMs: r.dcache_dirty_ms,
                gpuMs: 0,
                detail: String(format: "CL=%.2fms(%.1fGB/s) DR=%.2fms(%.1fGB/s)", r.dcache_clean_ms, r.dcache_clean_gbps, r.dcache_dirty_ms, r.dcache_dirty_gbps),
                status: r.dcache_dirty_ms > 0 ? "OK" : "FAIL"
            ),
        ]
    }

    private nonisolated static func compileLibrarySync(dev: MTLDevice) throws -> MTLLibrary {
        let opts = MTLCompileOptions()
        opts.mathMode = .fast
        return try dev.makeLibrary(source: BenchShaders.mslSource, options: opts)
    }

    // MARK: - B1 FP32 Compute
    private nonisolated static func runFP32(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        guard let fn = lib.makeFunction(name: "bench_fp32_fma"),
              let pso = try? dev.makeComputePipelineState(function: fn) else {
            return failedItem("B1", "FP32 Compute ALU", "Compute", "GFLOPS", 1220, "Android 1319MHz: 1220 (1400MHz: 1285)")
        }
        let threads = 262_144
        let iters: UInt32 = 128
        let dispatches = 8
        guard let outBuf = dev.makeBuffer(length: threads * MemoryLayout<SIMD4<Float>>.stride, options: .storageModeShared) else {
            return failedItem("B1", "FP32 Compute ALU", "Compute", "GFLOPS", 1220, "Android 1319MHz: 1220 (1400MHz: 1285)")
        }
        let ptr = outBuf.contents().bindMemory(to: Float.self, capacity: threads * 4)
        for i in stride(from: 0, to: threads * 4, by: 64) { ptr[i] = 0.5 + Float(i & 1023) * 0.0001 }
        var pWarm = ComputeParams(iters: 32, m1: SIMD4(0.491, 0.493, 0.495, 0.497), k1: SIMD4(0.13, 0.17, 0.19, 0.23), m2: SIMD4(0.489, 0.487, 0.483, 0.479), k2: SIMD4(0.29, 0.31, 0.37, 0.41))
        var pRun = pWarm; pRun.iters = iters
        let tg = MTLSize(width: min(256, pso.maxTotalThreadsPerThreadgroup), height: 1, depth: 1)
        let grid = MTLSize(width: threads, height: 1, depth: 1)

        if let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() {
            enc.setComputePipelineState(pso)
            enc.setBuffer(outBuf, offset: 0, index: 0)
            enc.setBytes(&pWarm, length: MemoryLayout<ComputeParams>.stride, index: 1)
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
        }

        let t0 = CACurrentMediaTime()
        guard let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else {
            return failedItem("B1", "FP32 Compute ALU", "Compute", "GFLOPS", 1220, "Android 1319MHz: 1220 (1400MHz: 1285)")
        }
        enc.setComputePipelineState(pso)
        enc.setBuffer(outBuf, offset: 0, index: 0)
        enc.setBytes(&pRun, length: MemoryLayout<ComputeParams>.stride, index: 1)
        for _ in 0..<dispatches {
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
        }
        enc.endEncoding()
        let tEnc = (CACurrentMediaTime() - t0) * 1000.0
        cb.commit()
        cb.waitUntilCompleted()
        let tTotal = (CACurrentMediaTime() - t0) * 1000.0

        let check = outBuf.contents().bindMemory(to: SIMD4<Float>.self, capacity: 1).pointee
        let valid = check.x.isFinite && check.x != 0
        let totalFlops = Double(threads) * Double(iters) * 512.0 * Double(dispatches)
        let gflops = valid ? (totalFlops / (tTotal * 1e-3)) / 1e9 : 0.0
        return BenchResultItem(
            id: "B1",
            title: "FP32 Compute Peak",
            category: "Compute",
            value: gflops,
            unit: "GFLOPS",
            androidRef: 1220.0,
            androidRefLabel: "Android 1319MHz: 1220 (1400: 1285)",
            higherIsBetter: true,
            cpuMs: tEnc,
            gpuMs: max(0, tTotal - tEnc),
            detail: String(format: "%.1f GFLOPs in %.1f ms | chk=%.2f", totalFlops / 1e9, tTotal, check.x),
            status: valid ? "OK" : "INVALID_OUT"
        )
    }

    // MARK: - B2 FP16 Compute
    private nonisolated static func runFP16(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        guard let fn = lib.makeFunction(name: "bench_fp16_fma"),
              let pso = try? dev.makeComputePipelineState(function: fn) else {
            return failedItem("B2", "FP16 Compute Peak", "Compute", "GFLOPS", 1206, "Android 1319MHz: 1206 (1400: 1277)")
        }
        let threads = 262_144
        let iters: UInt32 = 128
        let dispatches = 8
        guard let outBuf = dev.makeBuffer(length: threads * MemoryLayout<SIMD4<Float>>.stride, options: .storageModeShared) else {
            return failedItem("B2", "FP16 Compute Peak", "Compute", "GFLOPS", 1206, "Android 1319MHz: 1206 (1400: 1277)")
        }
        let ptr = outBuf.contents().bindMemory(to: Float.self, capacity: threads * 4)
        for i in stride(from: 0, to: threads * 4, by: 64) { ptr[i] = 0.5 + Float(i & 255) * 0.001 }
        var pWarm = ComputeParams(iters: 32, m1: SIMD4(0.496, 0.495, 0.494, 0.493), k1: SIMD4(0.14, 0.15, 0.16, 0.17), m2: SIMD4(0.492, 0.491, 0.490, 0.489), k2: SIMD4(0.18, 0.19, 0.20, 0.21))
        var pRun = pWarm; pRun.iters = iters
        let tg = MTLSize(width: min(256, pso.maxTotalThreadsPerThreadgroup), height: 1, depth: 1)
        let grid = MTLSize(width: threads, height: 1, depth: 1)

        if let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() {
            enc.setComputePipelineState(pso)
            enc.setBuffer(outBuf, offset: 0, index: 0)
            enc.setBytes(&pWarm, length: MemoryLayout<ComputeParams>.stride, index: 1)
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
        }

        let t0 = CACurrentMediaTime()
        guard let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else {
            return failedItem("B2", "FP16 Compute Peak", "Compute", "GFLOPS", 1206, "Android 1319MHz: 1206 (1400: 1277)")
        }
        enc.setComputePipelineState(pso)
        enc.setBuffer(outBuf, offset: 0, index: 0)
        enc.setBytes(&pRun, length: MemoryLayout<ComputeParams>.stride, index: 1)
        for _ in 0..<dispatches {
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
        }
        enc.endEncoding()
        let tEnc = (CACurrentMediaTime() - t0) * 1000.0
        cb.commit()
        cb.waitUntilCompleted()
        let tTotal = (CACurrentMediaTime() - t0) * 1000.0

        let check = outBuf.contents().bindMemory(to: SIMD4<Float>.self, capacity: 1).pointee
        let valid = check.x.isFinite && check.x != 0
        let totalFlops = Double(threads) * Double(iters) * 512.0 * Double(dispatches)
        let gflops = valid ? (totalFlops / (tTotal * 1e-3)) / 1e9 : 0.0
        return BenchResultItem(
            id: "B2",
            title: "FP16 Compute Peak",
            category: "Compute",
            value: gflops,
            unit: "GFLOPS",
            androidRef: 1206.0,
            androidRefLabel: "Android 1319MHz: 1206 (1400: 1277)",
            higherIsBetter: true,
            cpuMs: tEnc,
            gpuMs: max(0, tTotal - tEnc),
            detail: String(format: "%.1f GFLOPs in %.1f ms | chk=%.2f", totalFlops / 1e9, tTotal, check.x),
            status: valid ? "OK" : "INVALID_OUT"
        )
    }

    // MARK: - B3 Global Memory Bandwidth
    private nonisolated static func runMemBandwidth(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        guard let fn = lib.makeFunction(name: "bench_mem_copy"),
              let pso = try? dev.makeComputePipelineState(function: fn) else {
            return failedItem("B3", "GPU Memory Bandwidth", "Memory", "GB/s", 46.0, "Android ~46 (LPDDR5X 68.2)")
        }
        let bufBytes = 32 * 1024 * 1024 // 32 MiB each -> 64 MiB per copy
        let threads = bufBytes / 64     // 524,288 threads, 4 x float4 (64B) each
        let dispatches = 16             // 1,024 MiB total R+W traffic
        guard let src = dev.makeBuffer(length: bufBytes, options: .storageModeShared),
              let dst = dev.makeBuffer(length: bufBytes, options: .storageModeShared) else {
            return failedItem("B3", "GPU Memory Bandwidth", "Memory", "GB/s", 46.0, "Android ~46 (LPDDR5X 68.2)")
        }
        // Seed first & last float4 so physical pages are faulted in
        let sp = src.contents().bindMemory(to: UInt32.self, capacity: bufBytes / 4)
        for i in stride(from: 0, to: bufBytes / 4, by: 1024) {
            sp[i] = 0x3f800000
        }
        let dp = dst.contents().bindMemory(to: UInt32.self, capacity: bufBytes / 4)
        for i in stride(from: 0, to: bufBytes / 4, by: 1024) {
            dp[i] = 0
        }

        let tg = MTLSize(width: min(256, pso.maxTotalThreadsPerThreadgroup), height: 1, depth: 1)
        let grid = MTLSize(width: threads, height: 1, depth: 1)

        // Warmup
        if let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() {
            enc.setComputePipelineState(pso)
            enc.setBuffer(src, offset: 0, index: 0)
            enc.setBuffer(dst, offset: 0, index: 1)
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
        }

        let t0 = CACurrentMediaTime()
        guard let cb = q.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else {
            return failedItem("B3", "GPU Memory Bandwidth", "Memory", "GB/s", 46.0, "Android ~46 (LPDDR5X 68.2)")
        }
        enc.setComputePipelineState(pso)
        for i in 0..<dispatches {
            enc.setBuffer((i % 2 == 0) ? src : dst, offset: 0, index: 0)
            enc.setBuffer((i % 2 == 0) ? dst : src, offset: 0, index: 1)
            enc.dispatchThreads(grid, threadsPerThreadgroup: tg)
        }
        enc.endEncoding()
        let tEnc = (CACurrentMediaTime() - t0) * 1000.0
        cb.commit()
        cb.waitUntilCompleted()
        let tTotal = (CACurrentMediaTime() - t0) * 1000.0

        let totalBytes = Double(bufBytes) * 2.0 * Double(dispatches)
        let gbps = (totalBytes / (tTotal * 1e-3)) / 1e9
        let ok = dp[0] == 0x3f800000
        return BenchResultItem(
            id: "B3",
            title: "GPU Memory Bandwidth",
            category: "Memory",
            value: gbps,
            unit: "GB/s",
            androidRef: 13.5,
            androidRefLabel: "Android 1319MHz: 13.5 (1400: 14.7)",
            higherIsBetter: true,
            cpuMs: tEnc,
            gpuMs: max(0, tTotal - tEnc),
            detail: String(format: "1024 MiB R+W in %.1f ms (WC shared) | ok=%d", tTotal, ok ? 1 : 0),
            status: ok ? "OK" : "CHECK_FAIL"
        )
    }

    // MARK: - B4a & B4b: Fullscreen 2944x1840 Alpha-Blend Fillrate (Private/AFBC vs Linear IOSurface)
    private nonisolated static func runFillrate(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> (BenchResultItem, BenchResultItem) {
        let W = 2944, H = 1840
        guard let vs = lib.makeFunction(name: "vs_quad"),
              let fs = lib.makeFunction(name: "fs_tex_blend") else {
            return (
                failedItem("B4a", "Fillrate 2944x1840 (Private)", "Raster", "GPix/s", 16.0, "Android ~16 (HW 26.4)"),
                failedItem("B4b", "Fillrate 2944x1840 (IOSurface)", "Raster", "GPix/s", 12.0, "Linear target ~12")
            )
        }
        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        rpd.colorAttachments[0].isBlendingEnabled = true
        rpd.colorAttachments[0].sourceRGBBlendFactor = .sourceAlpha
        rpd.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
        rpd.colorAttachments[0].sourceAlphaBlendFactor = .one
        rpd.colorAttachments[0].destinationAlphaBlendFactor = .oneMinusSourceAlpha
        guard let pso = try? dev.makeRenderPipelineState(descriptor: rpd) else {
            return (
                failedItem("B4a", "Fillrate 2944x1840 (Private)", "Raster", "GPix/s", 16.0, "Android ~16 (HW 26.4)"),
                failedItem("B4b", "Fillrate 2944x1840 (IOSurface)", "Raster", "GPix/s", 12.0, "Linear target ~12")
            )
        }
        let sd = MTLSamplerDescriptor()
        sd.minFilter = .linear
        sd.magFilter = .linear
        sd.sAddressMode = .clampToEdge
        sd.tAddressMode = .clampToEdge
        guard let samp = dev.makeSamplerState(descriptor: sd),
              let srcTex = makeCheckerTexture(dev: dev, width: 1024, height: 1024) else {
            return (
                failedItem("B4a", "Fillrate 2944x1840 (Private)", "Raster", "GPix/s", 16.0, "Android ~16 (HW 26.4)"),
                failedItem("B4b", "Fillrate 2944x1840 (IOSurface)", "Raster", "GPix/s", 12.0, "Linear target ~12")
            )
        }

        let privDesc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: W, height: H, mipmapped: false)
        privDesc.usage = [.renderTarget, .shaderRead]
        privDesc.storageMode = .private
        let privTex = dev.makeTexture(descriptor: privDesc)

        let ioSurf = makeIOSurface(width: W, height: H)
        let linDesc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: W, height: H, mipmapped: false)
        linDesc.usage = [.renderTarget, .shaderRead]
        let linTex = ioSurf.flatMap { dev.makeTexture(descriptor: linDesc, iosurface: $0, plane: 0) }

        func measureTarget(id: String, title: String, ref: Double, refLabel: String, target: MTLTexture?) -> BenchResultItem {
            guard let target = target else { return failedItem(id, title, "Raster", "GPix/s", ref, refLabel) }
            let layers = 16
            let passes = 6
            var u = QuadUniforms(rect: SIMD4(-1, -1, 2, 2), tint: SIMD4(0.95, 0.92, 1.0, 0.45), params: .zero)

            // Warmup
            if let cb = q.makeCommandBuffer() {
                let rp = MTLRenderPassDescriptor()
                rp.colorAttachments[0].texture = target
                rp.colorAttachments[0].loadAction = .clear
                rp.colorAttachments[0].clearColor = MTLClearColor(red: 0.1, green: 0.1, blue: 0.12, alpha: 1)
                rp.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                    enc.setRenderPipelineState(pso)
                    enc.setFragmentTexture(srcTex, index: 0)
                    enc.setFragmentSamplerState(samp, index: 0)
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    enc.endEncoding()
                }
                cb.commit()
                cb.waitUntilCompleted()
            }

            let t0 = CACurrentMediaTime()
            guard let cb = q.makeCommandBuffer() else { return failedItem(id, title, "Raster", "GPix/s", ref, refLabel) }
            for p in 0..<passes {
                let rp = MTLRenderPassDescriptor()
                rp.colorAttachments[0].texture = target
                rp.colorAttachments[0].loadAction = (p == 0) ? .clear : .load
                rp.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                    enc.setRenderPipelineState(pso)
                    enc.setFragmentTexture(srcTex, index: 0)
                    enc.setFragmentSamplerState(samp, index: 0)
                    for l in 0..<layers {
                        u.tint.x = 0.85 + 0.01 * Float(l)
                        enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                        enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    }
                    enc.endEncoding()
                }
            }
            let tEnc = (CACurrentMediaTime() - t0) * 1000.0
            cb.commit()
            cb.waitUntilCompleted()
            let tTotal = (CACurrentMediaTime() - t0) * 1000.0

            let totalPix = Double(W) * Double(H) * Double(layers * passes)
            let gpix = (totalPix / (tTotal * 1e-3)) / 1e9
            return BenchResultItem(
                id: id,
                title: title,
                category: "Raster",
                value: gpix,
                unit: "GPix/s",
                androidRef: ref,
                androidRefLabel: refLabel,
                higherIsBetter: true,
                cpuMs: tEnc,
                gpuMs: max(0, tTotal - tEnc),
                detail: String(format: "%d layers x %d passes in %.1f ms (%.2f ms/pass)", layers, passes, tTotal, tTotal / Double(passes)),
                status: "OK"
            )
        }

        let rA = measureTarget(id: "B4a", title: "Fillrate 2944x1840 (Private)", ref: 23.2, refLabel: "Android 1319MHz: 23.2 GPix/s", target: privTex)
        let rB = measureTarget(id: "B4b", title: "Fillrate 2944x1840 (IOSurface)", ref: 23.2, refLabel: "Android 1319MHz: 23.2 GPix/s", target: linTex)
        return (rA, rB)
    }

    // MARK: - B5: Stage Manager Glass Blur Compositor Replica (120 Hz budget = 8.33 ms)
    private nonisolated static func runStageManagerBlur(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        let W = 2944, H = 1840, BW = 736, BH = 460
        guard let vs = lib.makeFunction(name: "vs_quad"),
              let fsBlend = lib.makeFunction(name: "fs_tex_blend"),
              let fsBlur = lib.makeFunction(name: "fs_blur9"),
              let fsGlass = lib.makeFunction(name: "fs_frosted_panel") else {
            return failedItem("B5", "Stage Manager 12-Pass Frame", "Compositor", "ms/frame", 5.0, "120Hz Target <= 6.5 ms")
        }
        func makePso(_ fs: MTLFunction, blend: Bool) -> MTLRenderPipelineState? {
            let d = MTLRenderPipelineDescriptor()
            d.vertexFunction = vs
            d.fragmentFunction = fs
            d.colorAttachments[0].pixelFormat = .bgra8Unorm
            if blend {
                d.colorAttachments[0].isBlendingEnabled = true
                d.colorAttachments[0].sourceRGBBlendFactor = .sourceAlpha
                d.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
                d.colorAttachments[0].sourceAlphaBlendFactor = .one
                d.colorAttachments[0].destinationAlphaBlendFactor = .oneMinusSourceAlpha
            }
            return try? dev.makeRenderPipelineState(descriptor: d)
        }
        guard let psoOpaque = makePso(fsBlend, blend: false),
              let psoBlur = makePso(fsBlur, blend: false),
              let psoGlass = makePso(fsGlass, blend: true),
              let wallpaper = makeCheckerTexture(dev: dev, width: 1024, height: 1024),
              let winTex = makeCheckerTexture(dev: dev, width: 1024, height: 768) else {
            return failedItem("B5", "Stage Manager 12-Pass Frame", "Compositor", "ms/frame", 5.0, "120Hz Target <= 6.5 ms")
        }
        let sd = MTLSamplerDescriptor()
        sd.minFilter = .linear; sd.magFilter = .linear
        sd.sAddressMode = .clampToEdge; sd.tAddressMode = .clampToEdge
        guard let samp = dev.makeSamplerState(descriptor: sd) else {
            return failedItem("B5", "Stage Manager 12-Pass Frame", "Compositor", "ms/frame", 5.0, "120Hz Target <= 6.5 ms")
        }

        func makeRT(_ w: Int, _ h: Int) -> MTLTexture? {
            let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: w, height: h, mipmapped: false)
            td.usage = [.renderTarget, .shaderRead]
            td.storageMode = .private
            return dev.makeTexture(descriptor: td)
        }
        guard let blurA = makeRT(BW, BH),
              let blurB = makeRT(BW, BH),
              let finalSurf = makeIOSurface(width: W, height: H),
              let finalRT = dev.makeTexture(descriptor: {
                  let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: W, height: H, mipmapped: false)
                  td.usage = [.renderTarget, .shaderRead]
                  return td
              }(), iosurface: finalSurf, plane: 0) else {
            return failedItem("B5", "Stage Manager 12-Pass Frame", "Compositor", "ms/frame", 5.0, "120Hz Target <= 6.5 ms")
        }

        let frames = 20
        var cpuSum = 0.0
        var totalSum = 0.0

        func encodeOneFrame(cb: MTLCommandBuffer, idx: Int) {
            // Pass 1: Downsample wallpaper -> blurA
            do {
                let rp = MTLRenderPassDescriptor()
                rp.colorAttachments[0].texture = blurA
                rp.colorAttachments[0].loadAction = .dontCare
                rp.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                    var u = QuadUniforms(rect: SIMD4(-1, -1, 2, 2), tint: SIMD4(1, 1, 1, 1), params: .zero)
                    enc.setRenderPipelineState(psoOpaque)
                    enc.setFragmentTexture(wallpaper, index: 0)
                    enc.setFragmentSamplerState(samp, index: 0)
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    enc.endEncoding()
                }
            }
            // Pass 2..5: 2x separable H+V 9-tap Gaussian blur
            for _ in 0..<2 {
                // H blur: blurA -> blurB
                let rpH = MTLRenderPassDescriptor()
                rpH.colorAttachments[0].texture = blurB
                rpH.colorAttachments[0].loadAction = .dontCare
                rpH.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rpH) {
                    var u = QuadUniforms(rect: SIMD4(-1, -1, 2, 2), tint: SIMD4(1, 1, 1, 1), params: SIMD4(1.5 / Float(BW), 0, 0, 0))
                    enc.setRenderPipelineState(psoBlur)
                    enc.setFragmentTexture(blurA, index: 0)
                    enc.setFragmentSamplerState(samp, index: 0)
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.setFragmentBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    enc.endEncoding()
                }
                // V blur: blurB -> blurA
                let rpV = MTLRenderPassDescriptor()
                rpV.colorAttachments[0].texture = blurA
                rpV.colorAttachments[0].loadAction = .dontCare
                rpV.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rpV) {
                    var u = QuadUniforms(rect: SIMD4(-1, -1, 2, 2), tint: SIMD4(1, 1, 1, 1), params: SIMD4(0, 1.5 / Float(BH), 0, 0))
                    enc.setRenderPipelineState(psoBlur)
                    enc.setFragmentTexture(blurB, index: 0)
                    enc.setFragmentSamplerState(samp, index: 0)
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.setFragmentBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    enc.endEncoding()
                }
            }
            // Pass 6..12: Main composite + 2 Stage Manager windows + 4 left sidebar cards + dock
            let rects: [SIMD4<Float>] = [
                SIMD4(-1.0, -1.0, 2.0, 2.0),   // wallpaper
                SIMD4(-0.55, -0.68, 1.05, 1.42), // window 1 (1406x972 equiv)
                SIMD4(-0.10, -0.58, 1.02, 1.32), // window 2 (overlapping)
                SIMD4(-0.96, 0.42, 0.30, 0.34),  // sidebar 1
                SIMD4(-0.96, 0.02, 0.30, 0.34),  // sidebar 2
                SIMD4(-0.96, -0.38, 0.30, 0.34), // sidebar 3
                SIMD4(-0.96, -0.78, 0.30, 0.34), // sidebar 4
                SIMD4(-0.62, -0.97, 1.24, 0.16), // frosted dock
            ]
            let dx = Float(idx % 10) * 0.004
            for (rIdx, r) in rects.enumerated() {
                let rp = MTLRenderPassDescriptor()
                rp.colorAttachments[0].texture = finalRT
                rp.colorAttachments[0].loadAction = (rIdx == 0) ? .dontCare : .load
                rp.colorAttachments[0].storeAction = .store
                if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                    var u = QuadUniforms(
                        rect: SIMD4(r.x + (rIdx == 2 ? dx : 0), r.y, r.z, r.w),
                        tint: SIMD4(0.9, 0.94, 1.0, rIdx == 0 ? 1.0 : 0.92),
                        params: .zero
                    )
                    if rIdx == 0 {
                        enc.setRenderPipelineState(psoOpaque)
                        enc.setFragmentTexture(wallpaper, index: 0)
                        enc.setFragmentSamplerState(samp, index: 0)
                    } else {
                        enc.setRenderPipelineState(psoGlass)
                        enc.setFragmentTexture(blurA, index: 0)
                        enc.setFragmentTexture(winTex, index: 1)
                        enc.setFragmentSamplerState(samp, index: 0)
                        enc.setFragmentBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    }
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                    enc.endEncoding()
                }
            }
        }

        // Warmup 2 frames
        for w in 0..<2 {
            if let cb = q.makeCommandBuffer() {
                encodeOneFrame(cb: cb, idx: w)
                cb.commit()
                cb.waitUntilCompleted()
            }
        }

        for f in 0..<frames {
            let t0 = CACurrentMediaTime()
            guard let cb = q.makeCommandBuffer() else { continue }
            encodeOneFrame(cb: cb, idx: f)
            let tEnc = (CACurrentMediaTime() - t0) * 1000.0
            cb.commit()
            cb.waitUntilCompleted()
            let tTot = (CACurrentMediaTime() - t0) * 1000.0
            cpuSum += tEnc
            totalSum += tTot
        }
        let avgCpu = cpuSum / Double(frames)
        let avgTot = totalSum / Double(frames)
        let avgGpu = max(0, avgTot - avgCpu)
        return BenchResultItem(
            id: "B5",
            title: "Stage Manager 13-Pass Frame",
            category: "Compositor",
            value: avgTot,
            unit: "ms/frame",
            androidRef: 1.75,
            androidRefLabel: "Android 1319MHz: 1.75 ms (570 FPS)",
            higherIsBetter: false,
            cpuMs: avgCpu,
            gpuMs: avgGpu,
            detail: String(format: "CPU=%.2f ms + GPU=%.2f ms (%.0f FPS eq.)", avgCpu, avgGpu, 1000.0 / max(avgTot, 0.01)),
            status: "OK"
        )
    }

    // MARK: - B6a & B6b: Draw Call CPU Overhead & Command Buffer Submit Latency
    private nonisolated static func runDrawAndSubmitOverhead(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> (BenchResultItem, BenchResultItem) {
        guard let vs = lib.makeFunction(name: "vs_quad"),
              let fs = lib.makeFunction(name: "fs_tex_blend"),
              let srcTex = makeCheckerTexture(dev: dev, width: 64, height: 64) else {
            return (
                failedItem("B6a", "Draw Call CPU Encode (500x)", "Overhead", "us/draw", 2.0, "Target <= 2.0 us/draw"),
                failedItem("B6b", "CB Submit+Wait Latency", "Overhead", "us/CB", 250.0, "Target <= 250 us/CB")
            )
        }
        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        let sd = MTLSamplerDescriptor()
        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 256, height: 256, mipmapped: false)
        td.usage = .renderTarget
        td.storageMode = .private
        guard let pso = try? dev.makeRenderPipelineState(descriptor: rpd),
              let samp = dev.makeSamplerState(descriptor: sd),
              let rt = dev.makeTexture(descriptor: td) else {
            return (
                failedItem("B6a", "Draw Call CPU Encode (500x)", "Overhead", "us/draw", 2.0, "Target <= 2.0 us/draw"),
                failedItem("B6b", "CB Submit+Wait Latency", "Overhead", "us/CB", 250.0, "Target <= 250 us/CB")
            )
        }

        // B6a: 500 draws in 1 render pass x 10 runs
        let drawsPerRun = 500
        let runs = 10
        var encSumMs = 0.0
        var totSumMs = 0.0
        for _ in 0..<runs {
            let t0 = CACurrentMediaTime()
            guard let cb = q.makeCommandBuffer() else { continue }
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = rt
            rp.colorAttachments[0].loadAction = .clear
            rp.colorAttachments[0].storeAction = .store
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                enc.setRenderPipelineState(pso)
                enc.setFragmentTexture(srcTex, index: 0)
                enc.setFragmentSamplerState(samp, index: 0)
                for d in 0..<drawsPerRun {
                    let x = Float(d % 25) * 0.08 - 1.0
                    let y = Float(d / 25) * 0.08 - 1.0
                    var u = QuadUniforms(rect: SIMD4(x, y, 0.06, 0.06), tint: SIMD4(1, 1, 1, 1), params: .zero)
                    enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                }
                enc.endEncoding()
            }
            let tEnc = (CACurrentMediaTime() - t0) * 1000.0
            cb.commit()
            cb.waitUntilCompleted()
            let tTot = (CACurrentMediaTime() - t0) * 1000.0
            encSumMs += tEnc
            totSumMs += tTot
        }
        let avgEncMs = encSumMs / Double(runs)
        let avgTotMs = totSumMs / Double(runs)
        let usPerDraw = (avgEncMs * 1000.0) / Double(drawsPerRun)

        // B6b: 50 synchronous CB roundtrips
        let cbCount = 50
        var uTiny = QuadUniforms(rect: SIMD4(-0.1, -0.1, 0.2, 0.2), tint: SIMD4(1, 1, 1, 1), params: .zero)
        let tB0 = CACurrentMediaTime()
        for _ in 0..<cbCount {
            guard let cb = q.makeCommandBuffer() else { continue }
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = rt
            rp.colorAttachments[0].loadAction = .clear
            rp.colorAttachments[0].storeAction = .store
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                enc.setRenderPipelineState(pso)
                enc.setFragmentTexture(srcTex, index: 0)
                enc.setFragmentSamplerState(samp, index: 0)
                enc.setVertexBytes(&uTiny, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
                enc.endEncoding()
            }
            cb.commit()
            cb.waitUntilCompleted()
        }
        let tBTotMs = (CACurrentMediaTime() - tB0) * 1000.0
        let usPerCB = (tBTotMs * 1000.0) / Double(cbCount)

        let itemA = BenchResultItem(
            id: "B6a",
            title: "Draw Call CPU Encode (500x)",
            category: "Overhead",
            value: usPerDraw,
            unit: "us/draw",
            androidRef: 1.33,
            androidRefLabel: "Android 1319MHz: 1.33 us/draw",
            higherIsBetter: false,
            cpuMs: avgEncMs,
            gpuMs: max(0, avgTotMs - avgEncMs),
            detail: String(format: "500 draws: CPU=%.2f ms, Total=%.2f ms", avgEncMs, avgTotMs),
            status: "OK"
        )
        let itemB = BenchResultItem(
            id: "B6b",
            title: "CB Submit+Wait Roundtrip",
            category: "Overhead",
            value: usPerCB,
            unit: "us/CB",
            androidRef: 523.0,
            androidRefLabel: "Android GL: 523 / VK: 13 us/CB",
            higherIsBetter: false,
            cpuMs: usPerCB / 1000.0,
            gpuMs: 0,
            detail: String(format: "%d CBs in %.1f ms (%.0f CB/s)", cbCount, tBTotMs, 1e6 / max(usPerCB, 1)),
            status: "OK"
        )
        return (itemA, itemB)
    }

    // MARK: - B7: IOSurface 21.6 MiB CPU-Dirty -> GPU Sync (Tests 4-Core dc cvac!)
    private nonisolated static func runIOSurfaceSync(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        let W = 2944, H = 1840
        guard let vs = lib.makeFunction(name: "vs_quad"),
              let fs = lib.makeFunction(name: "fs_tex_blend"),
              let surf = makeIOSurface(width: W, height: H) else {
            return failedItem("B7", "IOSurface 21.6MiB Cache Sync", "Memory", "ms", 2.0, "Target <= 2.0 ms")
        }
        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: W, height: H, mipmapped: false)
        td.usage = .shaderRead
        let rtd = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 64, height: 64, mipmapped: false)
        rtd.usage = .renderTarget
        rtd.storageMode = .private
        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        let sd = MTLSamplerDescriptor()
        guard let tex = dev.makeTexture(descriptor: td, iosurface: surf, plane: 0),
              let rt = dev.makeTexture(descriptor: rtd),
              let pso = try? dev.makeRenderPipelineState(descriptor: rpd),
              let samp = dev.makeSamplerState(descriptor: sd) else {
            return failedItem("B7", "IOSurface 21.6MiB Cache Sync", "Memory", "ms", 2.0, "Target <= 2.0 ms")
        }

        // Touch pages once
        IOSurfaceLock(surf, [], nil)
        let bytes = IOSurfaceGetAllocSize(surf)
        memset(IOSurfaceGetBaseAddress(surf), 0x42, bytes)
        IOSurfaceUnlock(surf, [], nil)

        var u = QuadUniforms(rect: SIMD4(-1, -1, 2, 2), tint: SIMD4(1, 1, 1, 1), params: .zero)
        let runs = 10
        // Warmup
        if let cb = q.makeCommandBuffer() {
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = .clear; rp.colorAttachments[0].storeAction = .store
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                enc.setRenderPipelineState(pso); enc.setFragmentTexture(tex, index: 0); enc.setFragmentSamplerState(samp, index: 0)
                enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6); enc.endEncoding()
            }
            cb.commit(); cb.waitUntilCompleted()
        }

        var sumMs = 0.0
        for r in 0..<runs {
            // Bump IOSurface seed via CPU write
            IOSurfaceLock(surf, [], nil)
            IOSurfaceGetBaseAddress(surf).storeBytes(of: UInt8(r & 0xff), as: UInt8.self)
            IOSurfaceUnlock(surf, [], nil)

            let t0 = CACurrentMediaTime()
            guard let cb = q.makeCommandBuffer() else { continue }
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = .clear; rp.colorAttachments[0].storeAction = .store
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                enc.setRenderPipelineState(pso); enc.setFragmentTexture(tex, index: 0); enc.setFragmentSamplerState(samp, index: 0)
                enc.setVertexBytes(&u, length: MemoryLayout<QuadUniforms>.stride, index: 0)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6); enc.endEncoding()
            }
            cb.commit(); cb.waitUntilCompleted()
            sumMs += (CACurrentMediaTime() - t0) * 1000.0
        }
        let avgMs = sumMs / Double(runs)
        let effGBs = (Double(bytes) / (avgMs * 1e-3)) / 1e9
        return BenchResultItem(
            id: "B7",
            title: "IOSurface 21.6MiB Sync",
            category: "Memory",
            value: avgMs,
            unit: "ms",
            androidRef: 0.25,
            androidRefLabel: "Android malloc dc cvac: 0.25 ms",
            higherIsBetter: false,
            cpuMs: avgMs,
            gpuMs: 0,
            detail: String(format: "%.1f MiB dirty-seed sync: %.2f ms (%.1f GB/s)", Double(bytes) / 1048576.0, avgMs, effGBs),
            status: "OK"
        )
    }

    // MARK: - B8: 3D Lit Geometry + Depth32Float (65,536 Tris @ 2944x1840)
    private nonisolated static func runGeometry3D(dev: MTLDevice, q: MTLCommandQueue, lib: MTLLibrary) -> BenchResultItem {
        let W = 2944, H = 1840
        guard let vs = lib.makeFunction(name: "vs_mesh"),
              let fs = lib.makeFunction(name: "fs_mesh") else {
            return failedItem("B8", "3D Lit Mesh (65K Tris)", "3D", "FPS", 120.0, "Target 120 FPS")
        }
        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        rpd.depthAttachmentPixelFormat = .depth32Float
        let dsd = MTLDepthStencilDescriptor()
        dsd.depthCompareFunction = .less
        dsd.isDepthWriteEnabled = true

        let ctd = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: W, height: H, mipmapped: false)
        ctd.usage = .renderTarget; ctd.storageMode = .private
        let dtd = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .depth32Float, width: W, height: H, mipmapped: false)
        dtd.usage = .renderTarget; dtd.storageMode = .private

        // Build 128 x 256 torus grid = 32,768 quads = 65,536 triangles = 196,608 vertices
        let nu = 128, nv = 256
        var verts: [MeshVertex] = []
        verts.reserveCapacity(nu * nv * 6)
        func torusPt(_ ui: Int, _ vi: Int) -> MeshVertex {
            let u = Float(ui) / Float(nu) * 2.0 * .pi
            let v = Float(vi) / Float(nv) * 2.0 * .pi
            let R: Float = 0.65, r: Float = 0.25 + 0.04 * sin(v * 6.0)
            let cu = cos(u), su = sin(u), cv = cos(v), sv = sin(v)
            let px = (R + r * cv) * cu
            let py = (R + r * cv) * su
            let pz = r * sv
            let nx = cv * cu, ny = cv * su, nz = sv
            return MeshVertex(pos: SIMD4(px, py, pz, Float(ui) / Float(nu)), nrm: SIMD4(nx, ny, nz, 0))
        }
        for i in 0..<nu {
            for j in 0..<nv {
                let p00 = torusPt(i, j)
                let p10 = torusPt(i + 1, j)
                let p01 = torusPt(i, j + 1)
                let p11 = torusPt(i + 1, j + 1)
                verts.append(p00); verts.append(p10); verts.append(p11)
                verts.append(p00); verts.append(p11); verts.append(p01)
            }
        }
        let triCount = verts.count / 3
        guard let pso = try? dev.makeRenderPipelineState(descriptor: rpd),
              let dss = dev.makeDepthStencilState(descriptor: dsd),
              let colorRT = dev.makeTexture(descriptor: ctd),
              let depthRT = dev.makeTexture(descriptor: dtd),
              let vbuf = dev.makeBuffer(bytes: verts, length: verts.count * MemoryLayout<MeshVertex>.stride, options: .storageModeShared) else {
            return failedItem("B8", "3D Lit Mesh (65K Tris)", "3D", "FPS", 120.0, "Target 120 FPS")
        }

        let frames = 20
        var cpuSum = 0.0
        var totSum = 0.0
        let aspect = Float(W) / Float(H)

        func mvpMatrix(angle: Float) -> simd_float4x4 {
            let ca = cos(angle), sa = sin(angle)
            let cb = cos(angle * 0.7), sb = sin(angle * 0.7)
            let rotY = simd_float4x4(
                SIMD4(ca, 0, -sa, 0),
                SIMD4(0, 1, 0, 0),
                SIMD4(sa, 0, ca, 0),
                SIMD4(0, 0, 0, 1)
            )
            let rotX = simd_float4x4(
                SIMD4(1, 0, 0, 0),
                SIMD4(0, cb, sb, 0),
                SIMD4(0, -sb, cb, 0),
                SIMD4(0, 0, 0, 1)
            )
            let scale = simd_float4x4(
                SIMD4(0.8 / aspect, 0, 0, 0),
                SIMD4(0, 0.8, 0, 0),
                SIMD4(0, 0, 0.3, 0),
                SIMD4(0, 0, 0.5, 1)
            )
            return scale * rotX * rotY
        }

        // Warmup
        if let cb = q.makeCommandBuffer() {
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = colorRT; rp.colorAttachments[0].loadAction = .clear; rp.colorAttachments[0].storeAction = .store
            rp.depthAttachment.texture = depthRT; rp.depthAttachment.loadAction = .clear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = .dontCare
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                var u = MeshUniforms(mvp: mvpMatrix(angle: 0), lightDir: SIMD4(0.4, 0.7, 0.9, 0), baseColor: SIMD4(0.95, 0.42, 0.25, 1))
                enc.setRenderPipelineState(pso); enc.setDepthStencilState(dss)
                enc.setVertexBuffer(vbuf, offset: 0, index: 0)
                enc.setVertexBytes(&u, length: MemoryLayout<MeshUniforms>.stride, index: 1)
                enc.setFragmentBytes(&u, length: MemoryLayout<MeshUniforms>.stride, index: 1)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: verts.count)
                enc.endEncoding()
            }
            cb.commit(); cb.waitUntilCompleted()
        }

        for f in 0..<frames {
            let t0 = CACurrentMediaTime()
            guard let cb = q.makeCommandBuffer() else { continue }
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = colorRT; rp.colorAttachments[0].loadAction = .clear; rp.colorAttachments[0].storeAction = .store
            rp.depthAttachment.texture = depthRT; rp.depthAttachment.loadAction = .clear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = .dontCare
            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                var u = MeshUniforms(mvp: mvpMatrix(angle: Float(f) * 0.12), lightDir: SIMD4(0.4, 0.7, 0.9, 0), baseColor: SIMD4(0.95, 0.42, 0.25, 1))
                enc.setRenderPipelineState(pso); enc.setDepthStencilState(dss)
                enc.setVertexBuffer(vbuf, offset: 0, index: 0)
                enc.setVertexBytes(&u, length: MemoryLayout<MeshUniforms>.stride, index: 1)
                enc.setFragmentBytes(&u, length: MemoryLayout<MeshUniforms>.stride, index: 1)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: verts.count)
                enc.endEncoding()
            }
            let tEnc = (CACurrentMediaTime() - t0) * 1000.0
            cb.commit(); cb.waitUntilCompleted()
            let tTot = (CACurrentMediaTime() - t0) * 1000.0
            cpuSum += tEnc
            totSum += tTot
        }
        let avgCpu = cpuSum / Double(frames)
        let avgTot = totSum / Double(frames)
        let fps = 1000.0 / max(avgTot, 0.01)
        let mtris = (Double(triCount) * fps) / 1e6
        return BenchResultItem(
            id: "B8",
            title: "3D Lit Mesh (65K Tris)",
            category: "3D",
            value: fps,
            unit: "FPS",
            androidRef: 405.0,
            androidRefLabel: "Android 1319MHz: 405 (1400: 500 FPS)",
            higherIsBetter: true,
            cpuMs: avgCpu,
            gpuMs: max(0, avgTot - avgCpu),
            detail: String(format: "%.2f ms/f (%.1f MTris/s, CPU=%.2f ms)", avgTot, mtris, avgCpu),
            status: "OK"
        )
    }

    // MARK: - Helpers
    private nonisolated static func makeCheckerTexture(dev: MTLDevice, width: Int, height: Int) -> MTLTexture? {
        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false)
        td.usage = .shaderRead
        guard let tex = dev.makeTexture(descriptor: td) else { return nil }
        var px = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0..<height {
            for x in 0..<width {
                let idx = (y * width + x) * 4
                let chk = ((x >> 5) ^ (y >> 5)) & 1
                px[idx + 0] = UInt8((x * 255) / max(width, 1))
                px[idx + 1] = UInt8((y * 255) / max(height, 1))
                px[idx + 2] = chk == 0 ? 220 : 64
                px[idx + 3] = 255
            }
        }
        tex.replace(region: MTLRegionMake2D(0, 0, width, height), mipmapLevel: 0, withBytes: px, bytesPerRow: width * 4)
        return tex
    }

    private nonisolated static func makeIOSurface(width: Int, height: Int) -> IOSurfaceRef? {
        let bpr = (width * 4 + 63) & ~63
        let props: [CFString: Any] = [
            kIOSurfaceWidth: width,
            kIOSurfaceHeight: height,
            kIOSurfaceBytesPerElement: 4,
            kIOSurfaceBytesPerRow: bpr,
            kIOSurfaceAllocSize: bpr * height,
            kIOSurfacePixelFormat: Int(0x42475241) // 'BGRA'
        ]
        return IOSurfaceCreate(props as CFDictionary)
    }

    private nonisolated static func failedItem(_ id: String, _ title: String, _ cat: String, _ unit: String, _ ref: Double, _ refLbl: String) -> BenchResultItem {
        BenchResultItem(id: id, title: title, category: cat, value: 0, unit: unit, androidRef: ref, androidRefLabel: refLbl, higherIsBetter: true, cpuMs: 0, gpuMs: 0, detail: "Pipeline/Resource creation failed", status: "FAIL")
    }

    private nonisolated static func saveLocal(report: BenchReport) {
        guard let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first,
              let data = try? JSONEncoder().encode(report) else { return }
        try? data.write(to: docs.appendingPathComponent("malibench-latest.json"), options: .atomic)
    }

    private nonisolated static func uploadReport(report: BenchReport) async -> String {
        guard let data = try? JSONEncoder().encode(report) else { return "Encode error" }
        let hosts = ["http://172.20.10.3:8765/_bench", "http://172.20.10.3:8088/_bench"]
        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = 3.0
        let session = URLSession(configuration: cfg)
        for h in hosts {
            guard let url = URL(string: h) else { continue }
            var req = URLRequest(url: url)
            req.httpMethod = "POST"
            req.setValue("application/json", forHTTPHeaderField: "Content-Type")
            req.httpBody = data
            if let (_, resp) = try? await session.data(for: req),
               let http = resp as? HTTPURLResponse, (200...299).contains(http.statusCode) {
                return "Uploaded to \(h)"
            }
        }
        return "Saved locally (Mac collector offline)"
    }
}
