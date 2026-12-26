// Long-duration TX regression: a fake PTY radio consumes audio at a sustained
// rate just above the bridge's target TX rate, and the capture is fed faster
// than real time by the same factor so 120 s of audio fits in ~20 s of wall
// time. This catches the bridge silently overflowing txIn_/txResampler when the
// link cannot carry 11520 B/s, and exercises post-TX recovery with a radio that
// takes 1200 ms to start sending receive samples again.
#include "Bridge.hpp"
#include "Config.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <util.h>
#include <vector>

using namespace std::chrono_literals;
using namespace trusdx;

static SpscRing<float>* capture;

// Controlled capture stub, as in test_session.cpp.
namespace trusdx {
AudioLink::AudioLink(SpscRing<uint8_t>& rx, SpscRing<float>& tx,
    const std::atomic<bool>& wanted, double rate)
    : rxRaw_(rx), txIn_(tx), txWanted_(wanted), rxRate_(rate),
      nominalStep_(rate / kDeviceSampleRate), rxResampler_(nominalStep_)
{
    capture = &tx;
}
AudioLink::~AudioLink() = default;
bool AudioLink::Start() { return true; }
void AudioLink::Stop() {}
bool AudioLink::Healthy() const { return true; }
double AudioLink::EstimatedRxRate() const { return rxRate_; }
} // namespace trusdx

static void Check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static std::string ReadBytes(int fd, size_t count, int timeoutMs = 2000)
{
    std::string out;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
        pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 20) <= 0) continue;
        char buf[4096];
        const ssize_t n = read(fd, buf, std::min(sizeof buf, count - out.size()));
        if (n > 0) out.append(buf, size_t(n));
    }
    return out;
}

static void Expect(int fd, const std::string& expected, int timeoutMs = 2000)
{
    const std::string actual = ReadBytes(fd, expected.size(), timeoutMs);
    if (actual != expected) {
        throw std::runtime_error("wire mismatch: expected " + expected + ", got " + actual);
    }
}

// Throttled fake radio: consumes the PTY at a steady byte rate unless raised.
class FakeRadioDrain
{
public:
    FakeRadioDrain(int fd, double bytesPerSec)
        : fd_(fd), rate_(bytesPerSec)
    {
        thread_ = std::thread([this] { Run(); });
    }
    ~FakeRadioDrain() { Stop(); }

    void SetRate(double bytesPerSec) { rate_.store(bytesPerSec, std::memory_order_relaxed); }
    void Stop()
    {
        if (thread_.joinable()) {
            stop_.store(true);
            thread_.join();
        }
    }
    std::string Snapshot()
    {
        std::lock_guard<std::mutex> lock(mu_);
        return buf_;
    }
    size_t WaitFor(const std::string& needle, int timeoutMs, size_t from = 0)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string s = Snapshot();
            const size_t at = s.find(needle, from);
            if (at != std::string::npos) return at;
            std::this_thread::sleep_for(5ms);
        }
        return std::string::npos;
    }

private:
    void Run()
    {
        char tmp[4096];
        double tokens = 0.0;
        auto last = std::chrono::steady_clock::now();
        while (!stop_.load(std::memory_order_relaxed)) {
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(now - last).count();
            last = now;
            const double rate = rate_.load(std::memory_order_relaxed);
            tokens = std::min(tokens + rate * dt, rate * 0.05); // 50 ms burst cap
            const size_t want = size_t(std::min<double>(tokens, sizeof tmp));
            if (want == 0) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            const ssize_t n = read(fd_, tmp, want);
            if (n > 0) {
                tokens -= double(n);
                std::lock_guard<std::mutex> lock(mu_);
                buf_.append(tmp, size_t(n));
            } else {
                std::this_thread::sleep_for(1ms);
            }
        }
    }

    int fd_;
    std::atomic<double> rate_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::string buf_;
    std::thread thread_;
};

int main()
{
    // TRUSDX_LONG_TX_SECONDS=120 runs the real-time 120 s variant; the default
    // scales the capture feed and fake radio drain by 6x to take about 20 s.
    const char* secondsEnv = std::getenv("TRUSDX_LONG_TX_SECONDS");
    const double audioSeconds = secondsEnv ? std::atof(secondsEnv) : 120.0;
    const double speedup = secondsEnv ? 1.0 : 6.0;
    // Observed sustained radio/link capacity on firmware 2.00x was ~10.56-10.6 kB/s.
    const double linkCapacity = 10700.0 * speedup;

    char directory[] = "/tmp/trusdx-longtx-XXXXXX";
    Check(mkdtemp(directory) != nullptr, "mkdtemp failed");
    int master, slave;
    char serialPath[128];
    Check(openpty(&master, &slave, serialPath, nullptr, nullptr) == 0, "openpty failed");
    termios t;
    tcgetattr(slave, &t);
    cfmakeraw(&t);
    tcsetattr(slave, TCSANOW, &t);
    fcntl(master, F_SETFL, O_NONBLOCK);

    Options options;
    options.port = serialPath;
    options.catLink = std::string(directory) + "/cat";
    options.txTimeoutSec = int(audioSeconds + 30);
    std::atomic<bool> stop{false};
    std::atomic<bool> feedStop{false};
    std::atomic<int64_t> pushed{0};
    std::thread feeder;
    int failures = 0;
    {
        Bridge bridge(options);
        std::thread worker([&] { bridge.Run(stop); });
        int client = -1;
        std::unique_ptr<FakeRadioDrain> radio;
        try {
            // Same radio initialization handshake as test_session.
            Expect(master, ";RX;MD2;UA2;", 6000);
            Check(WriteAll(master, "US\x80\x81", 4), "fake RX write failed");
            const std::string info = "IF0001407400000000+000000000020000000;";
            Expect(master, "FA;");
            WriteAll(master, ";FA00014074000;US\x80\x81", 19);
            Expect(master, "MD;");
            WriteAll(master, ";MD2;US\x80\x81", 9);
            Expect(master, "IF;");
            const std::string state = ";" + info + "US\x80\x81";
            WriteAll(master, state.data(), state.size());
            client = open(options.catLink.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
            Check(client >= 0, "CAT client open failed");
            std::this_thread::sleep_for(300ms); // let startup finish before forwarding
            WriteAll(client, "ID;", 3);
            Expect(client, "ID020;");
            WriteAll(client, "IF;", 3);
            Expect(master, "IF;", 1000);
            const std::string liveInfo = ";" + info;
            WriteAll(master, liveInfo.data(), liveInfo.size());
            Expect(client, info, 1000);

            // Key up.
            WriteAll(client, "TX0;", 4);
            Expect(master, "TX0;", 1000);

            radio = std::make_unique<FakeRadioDrain>(master, linkCapacity);
            const int64_t totalSamples = int64_t(audioSeconds * kDeviceSampleRate);
            const size_t chunkSamples = size_t(kDeviceSampleRate / 50.0 * speedup);
            std::vector<float> chunk(chunkSamples, 0.25f);
            feeder = std::thread([&] {
                const auto start = std::chrono::steady_clock::now();
                while (!feedStop.load() && pushed.load() < totalSamples) {
                    const int64_t at = pushed.load();
                    const auto due = start
                        + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(double(at) / (kDeviceSampleRate * speedup)));
                    std::this_thread::sleep_until(due);
                    const size_t n = size_t(std::min<int64_t>(chunkSamples, totalSamples - at));
                    capture->Push(chunk.data(), n);
                    pushed.fetch_add(int64_t(n));
                }
            });

            const auto feedDeadline = std::chrono::steady_clock::now()
                + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(audioSeconds / speedup + 10.0));
            while (pushed.load() < totalSamples && std::chrono::steady_clock::now() < feedDeadline) {
                std::this_thread::sleep_for(10ms);
            }
            feedStop = true;
            if (feeder.joinable()) feeder.join();
            Check(pushed.load() == totalSamples, "capture feeder did not finish");
            // Let the bridge drain what is buffered before unkeying.
            std::this_thread::sleep_for(std::chrono::milliseconds(500));

            // Unkey. The bridge sleeps 200 ms, writes ';', then writes RX;.
            WriteAll(client, "RX;", 3);
            const size_t endMarker = radio->WaitFor(";RX;", 3000);
            Check(endMarker != std::string::npos, "no end-of-audio terminator/RX on the wire");
            const size_t audioBytes = endMarker; // ';' never appears in audio (0x3B -> 0x3A)
            const double expectedBytes = double(totalSamples) * kRadioTxRate / kDeviceSampleRate;
            std::printf("long TX: %lld samples fed, %zu bytes sent (expected %.0f, %.2f%%)\n",
                (long long)pushed.load(), audioBytes, expectedBytes,
                100.0 * double(audioBytes) / expectedBytes);
            Check(double(audioBytes) >= expectedBytes * 0.985,
                "sustained TX dropped audio: the bridge could not deliver the captured stream");

            // Recovery sequence: UA0; then UA1/UA2;, then RX;. Withhold receive
            // samples for 1200 ms, past the 800 ms first wait (observed radio
            // backlog after long TX is ~0.8 s), so the immediate retry must run.
            radio->SetRate(20'000'000.0); // let the remaining commands through promptly
            const size_t recoverStart = radio->WaitFor(";RX;UA0;UA2;RX;", 2000, endMarker);
            Check(recoverStart != std::string::npos, "incomplete recovery sequence");
            const size_t recoverEnd = recoverStart + std::strlen(";RX;UA0;UA2;RX;");
            std::this_thread::sleep_for(1200ms);
            // Simulate continuous receive samples once the radio resumes. Keep
            // them coming so the retry's WaitAudio sees audio arriving after its
            // own RX; command.
            for (int i = 0; i < 30; ++i) {
                Check(WriteAll(master, i == 0 ? "US\x80\x81" : "\x80\x81", i == 0 ? 4 : 2),
                    "fake RX resume failed");
                std::this_thread::sleep_for(50ms);
            }
            Check(radio->WaitFor("RX;UA0;", 1500, recoverEnd) != std::string::npos,
                "failed post-TX recovery was not retried");
            std::this_thread::sleep_for(300ms);

            // Radio is receiving again: a non-cached RX command must now be
            // forwarded and answered (proves recovery finished, writer unstalled).
            radio->SetRate(20'000'000.0);
            const size_t beforeFw = radio->Snapshot().size();
            WriteAll(client, "FW;", 3);
            Check(radio->WaitFor("FW;", 1500, beforeFw) != std::string::npos,
                "post-TX CAT command was not forwarded after recovery");
            WriteAll(master, ";FW4000;", 8);
            Expect(client, "FW4000;", 1000);

            stop = true;
            worker.join();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "FAIL: %s\n", e.what());
            failures = 1;
        }
        feedStop = true;
        if (feeder.joinable()) feeder.join();
        if (radio) radio->Stop();
        if (client >= 0) close(client);
        stop = true;
        if (worker.joinable()) worker.join();
    }
    close(master);
    close(slave);
    rmdir(directory);
    if (!failures) std::puts("long TX session test passed");
    return failures;
}
