// Post-TX recovery follow-ups against a fake PTY radio: Fake It restore setter
// during recovery, UA/? leak suppression through RX resume + grace, late resume
// logging, and no stale ptt: RX log on an RX while idle.
#include "Bridge.hpp"
#include "Config.hpp"

#include <atomic>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace trusdx;
static SpscRing<float>* capture;

// Controlled capture: tests feed samples explicitly; never open an audio device.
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

static void ExpectQuiet(int fd, int timeoutMs = 100)
{
    pollfd p = {fd, POLLIN, 0};
    Check(poll(&p, 1, timeoutMs) == 0, "unexpected bytes (leaked UA/?/reply or squelch)");
}

static std::string ReadFile(const std::string& path)
{
    std::string out;
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) out.append(buf, size_t(n));
    close(fd);
    return out;
}

int main()
{
    char directory[] = "/tmp/trusdx-recovery-XXXXXX";
    Check(mkdtemp(directory) != nullptr, "mkdtemp failed");
    const std::string logPath = std::string(directory) + "/bridge.log";
    const int logFd = open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    Check(logFd >= 0, "log file open failed");
    Check(dup2(logFd, STDERR_FILENO) >= 0, "stderr redirect failed");
    close(logFd);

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
    options.txTimeoutSec = 30;
    std::atomic<bool> stop{false};
    int failures = 0;
    {
        Bridge bridge(options);
        std::thread worker([&] { bridge.Run(stop); });
        int client = -1;
        try {
            // Same initialization handshake as test_session.
            Expect(master, ";RX;MD2;UA2;", 5000);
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
            std::this_thread::sleep_for(200ms);
            ExpectQuiet(client);

            // ---- Part 1: Fake It restore FA during recovery ----
            // Simulate Fake It shifting the dial -500 Hz before keying.
            WriteAll(client, "FA00014075000;", 14);
            Expect(master, "FA00014075000;", 500);
            WriteAll(client, "TX0;", 4);
            Expect(master, "TX0;", 500);
            std::string txInfo = info;
            txInfo.replace(2, 11, "00014075000");
            txInfo[28] = '1';
            WriteAll(client, "IF;", 3);
            Expect(client, txInfo, 500); // TX-time poll uses the shifted cache.

            WriteAll(client, "RX;", 3);
            Expect(master, ";RX;", 600);
            Expect(master, "UA0;", 250);
            WriteAll(master, ";UA0;", 5);
            // The restore setter arrives during the reset, after unkey: it must
            // reach the radio immediately and update the cache for polls.
            WriteAll(client, "FA00014074000;FA;", 17);
            Expect(master, "FA00014074000;", 250);
            Expect(client, "FA00014074000;", 250);
            std::string restoreInfo = info;
            restoreInfo.replace(2, 11, "00014074000");
            WriteAll(client, "IF;", 3);
            Expect(client, restoreInfo, 250); // Cache already restored during reset.
            Expect(master, "UA2;", 500);
            WriteAll(master, ";UA2;", 5);
            Expect(master, "RX;", 250);
            WriteAll(master, "US\x80\x81", 4);
            ExpectQuiet(client, 200);
            ExpectQuiet(master, 200);

            // ---- Part 2: failed recovery, late UA replies, late resume ----
            WriteAll(client, "TX0;", 4);
            Expect(master, "TX0;", 500);
            std::this_thread::sleep_for(150ms); // non-zero keyed duration
            WriteAll(client, "RX;", 3);
            Expect(master, ";RX;", 600);
            Expect(master, "UA0;", 250);
            WriteAll(master, ";UA0;", 5);
            Expect(master, "UA2;", 500);
            WriteAll(master, ";UA2;", 5);
            Expect(master, "RX;", 250);
            // Withhold samples: the first 800 ms wait times out and the retry starts.
            Expect(master, "RX;", 1400);
            WriteAll(master, "?;", 2);
            Expect(master, "UA0;", 250);
            WriteAll(master, "UA0;", 4);
            // Delayed replies to the reset's UA commands during the retry wait.
            WriteAll(master, ";UA0;UA2;?;", 11);
            Expect(master, "UA2;", 500);
            WriteAll(master, "UA2;", 4);
            Expect(master, "RX;", 250);
            ExpectQuiet(client, 300);

            // The retry (1000 ms) also times out; late replies after it still stay
            // hidden until RX audio actually resumes.
            std::this_thread::sleep_for(900ms);
            WriteAll(master, ";UA0;UA2;", 9);
            ExpectQuiet(client, 300);

            // RX audio finally returns. Late recovery must be logged, and delayed
            // UA replies within the grace period must still be hidden.
            WriteAll(master, "US\x80\x81", 4);
            std::this_thread::sleep_for(100ms);
            WriteAll(master, ";UA0;UA2;", 9);
            ExpectQuiet(client, 250);
            std::this_thread::sleep_for(800ms); // grace period expired
            WriteAll(master, ";UA0;", 5);
            ExpectQuiet(client, 200); // Unsolicited UA never reaches the client.
            // An explicit client UA query is forwarded and its reply delivered.
            WriteAll(client, "UA1;", 4);
            Expect(master, "UA1;", 1000);
            WriteAll(master, ";UA1;", 5);
            Expect(client, "UA1;", 1000);

            // ---- Part 3: RX while already receiving logs no stale ptt: RX ----
            WriteAll(client, "RX;", 3);
            Expect(master, "RX;", 500);
            ExpectQuiet(client, 100);
            std::this_thread::sleep_for(200ms);

            stop = true;
            worker.join();
        } catch (const std::exception& e) {
            std::fprintf(stdout, "FAIL: %s\n", e.what());
            std::fprintf(stderr, "FAIL: %s\n", e.what());
            failures = 1;
        }
        stop = true;
        if (worker.joinable()) worker.join();
        if (client >= 0) close(client);
    }
    close(master);
    close(slave);
    if (!failures) {
        const std::string log = ReadFile(logPath);
        if (log.find("keyed 0.0 s") != std::string::npos) {
            std::puts("FAIL: stale ptt: RX log printed for an RX while already receiving");
            failures = 1;
        }
        if (log.find("radio: receive audio resumed") == std::string::npos) {
            std::puts("FAIL: late RX audio resume after a failed reset was not logged");
            failures = 1;
        }
    }
    rmdir(directory);
    if (!failures) std::puts("post-TX recovery follow-up tests passed");
    return failures;
}
