// Decky beat listener: captures the Mac's system audio (ScreenCaptureKit) and prints
// "B <strength 0-9>" on every bass beat. Needs Screen & System Audio Recording permission.
import Foundation
import ScreenCaptureKit
import AVFoundation
import CoreMedia

setvbuf(stdout, nil, _IOLBF, 0)

// every line also goes to Decky (deck.py) over localhost UDP 4211
let udpFd = socket(AF_INET, SOCK_DGRAM, 0)
var udpDst = sockaddr_in()
udpDst.sin_family = sa_family_t(AF_INET)
udpDst.sin_port = in_port_t(4211).bigEndian
udpDst.sin_addr.s_addr = inet_addr("127.0.0.1")
func out(_ line: String) {
    print(line)
    var dst = udpDst
    let bytes = Array((line + "\n").utf8)
    _ = withUnsafePointer(to: &dst) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sendto(udpFd, bytes, bytes.count, 0, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
    }
}

var audioBuffers = 0
final class Beat: NSObject, SCStreamOutput, SCStreamDelegate {
    var lp: Float = 0                  // low-pass state (bass)
    var lpAlpha: Float = 0
    var hopEnergy: Float = 0, hopCount = 0
    let hop = 512                      // ~10.7 ms at 48 kHz
    var hist: [Float] = []             // recent hop energies (~1.2 s)
    var lastBeat = Date.distantPast
    var lastLevel = Date.distantPast

    func stream(_ s: SCStream, didOutputSampleBuffer sb: CMSampleBuffer, of type: SCStreamOutputType) {
        if type == .audio { audioBuffers += 1 }
        guard type == .audio, let fmt = sb.formatDescription?.audioStreamBasicDescription else { return }
        if lpAlpha == 0 { let dt = 1 / Float(fmt.mSampleRate); let rc = 1 / (2 * Float.pi * 150); lpAlpha = dt / (rc + dt) }
        var abl = AudioBufferList(); var block: CMBlockBuffer?
        guard CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sb, bufferListSizeNeededOut: nil, bufferListOut: &abl,
              bufferListSize: MemoryLayout<AudioBufferList>.size, blockBufferAllocator: nil, blockBufferMemoryAllocator: nil,
              flags: 0, blockBufferOut: &block) == noErr else { return }
        let buf = abl.mBuffers                          // first channel is enough for bass
        guard let p = buf.mData?.assumingMemoryBound(to: Float.self) else { return }
        let n = Int(buf.mDataByteSize) / MemoryLayout<Float>.size
        for i in 0..<n {
            lp += lpAlpha * (p[i] - lp)
            hopEnergy += lp * lp; hopCount += 1
            if hopCount == hop { onHop(hopEnergy / Float(hop)); hopEnergy = 0; hopCount = 0 }
        }
    }

    func onHop(_ e: Float) {
        hist.append(e); if hist.count > 112 { hist.removeFirst() }
        guard hist.count > 40 else { return }
        let avg = hist.reduce(0, +) / Float(hist.count)
        let now = Date()
        if e > 1.45 * avg && e > 3e-5 && now.timeIntervalSince(lastBeat) > 0.22 {
            lastBeat = now
            let strength = min(9, max(1, Int((e / max(avg, 1e-9) - 1) * 3)))
            out("B \(strength)")
        }
        if now.timeIntervalSince(lastLevel) > 1 { lastLevel = now; out("L \(String(format: "%.6f", avg))") }
    }

    func stream(_ s: SCStream, didStopWithError error: Error) { out("E \(error.localizedDescription)"); exit(2) }
}

let beat = Beat()
var keepStream: SCStream?          // must outlive the Task or capture stops
Task {
    do {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
        guard let display = content.displays.first else { out("E no display"); exit(1) }
        let filter = SCContentFilter(display: display, excludingWindows: [])
        let cfg = SCStreamConfiguration()
        cfg.capturesAudio = true
        cfg.excludesCurrentProcessAudio = true
        cfg.sampleRate = 48000
        cfg.channelCount = 1
        cfg.width = 2; cfg.height = 2
        cfg.minimumFrameInterval = CMTime(value: 1, timescale: 1)
        let stream = SCStream(filter: filter, configuration: cfg, delegate: beat)
        keepStream = stream
        try stream.addStreamOutput(beat, type: .audio, sampleHandlerQueue: DispatchQueue(label: "audio"))
        try stream.addStreamOutput(beat, type: .screen, sampleHandlerQueue: DispatchQueue(label: "video"))
        try await stream.startCapture()
        out("READY")
        DispatchQueue.global().asyncAfter(deadline: .now() + 3) { out("D buffers=\(audioBuffers)") }
    } catch {
        out("E \(error.localizedDescription)"); sleep(20); exit(1)
    }
}
RunLoop.main.run()
