#include "robot_behavior.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

static const int kChannelCount = 29;
static const int kDisabledChannel = 28;
static const int kTickMs = 10;
static const int kOwnerHandoffMs = 120;
static const int kOwnerHandoffDeadbandPwm = 5;
static const int kExpressionOutTimeoutMs = 3000;
static const int kExpressionTimeoutReturnMs = 300;
static const size_t kMaxExpressionFramesPerChunk = 4;
static const size_t kMaxEventQueue = 512;
// Bound queued latency as well as memory. At the 10 ms behavior tick, sixteen
// frames represent at most about 160 ms; on overflow the oldest stale frame is
// discarded and the newest requested pose is retained.
static const size_t kMaxSerialTxQueue = 16;
static const int kSerialWritePollMs = 100;
static const char* kLsc32SerialDevice = "/dev/ttyS0";

struct ChannelConfig {
    int center;
    int min_pwm;
    int max_pwm;
    bool enabled;
};

// 0~14 use the supplied 29-channel calibration table. 15~27 use the
// widest union of that table, the existing FaceSetD calibration points,
// and the configured center. Channel 28 is intentionally never written.
static const ChannelConfig kChannels[kChannelCount] = {
    {1581, 1550, 1690, true},  // 0  left brow tail
    {1389, 1280, 1420, true},  // 1  right brow inner
    {1433, 1180, 1600, true},  // 2  right brow middle
    {1581, 1414, 1834, true},  // 3  right brow tail
    {1270, 1165, 1540, true},  // 4  left brow inner
    {1685, 1415, 1790, true},  // 5  left brow outer
    {1470, 1400, 1685, true},  // 6  left upper eyelid
    {1478, 1210, 1548, true},  // 7  right upper eyelid
    {1418, 1120, 1840, true},  // 8  left eye vertical
    {1633, 1211, 1931, true},  // 9  right eye vertical
    {1567, 1070, 1880, true},  // 10 left eye horizontal
    {1352, 1039, 1849, true},  // 11 right eye horizontal
    {1574, 1320, 1574, true},  // 12 left cheek
    {1441, 1441, 1695, true},  // 13 right cheek
    {1707, 1460, 1707, true},  // 14 nose
    {1085, 1050, 1212, true},  // 15 upper lip center
    {1685, 1580, 1685, true},  // 16 upper lip center auxiliary
    {2041, 1985, 2110, true},  // 17 lower lip center
    {1433, 1370, 1480, true},  // 18 lower lip center auxiliary
    {1025, 1001, 1050, true},  // 19 upper lip left
    {1915, 1891, 1940, true},  // 20 upper lip right
    {1385, 1300, 1516, true},  // 21 lower lip left
    {1629, 1498, 1714, true},  // 22 lower lip right
    {1638, 1416, 1680, true},  // 23 left mouth corner
    {1959, 1761, 2049, true},  // 24 left mouth corner
    {1391, 1349, 1613, true},  // 25 right mouth corner
    {1130, 1040, 1328, true},  // 26 right mouth corner
    {1567, 1505, 1685, true},  // 27 jaw vertical
    {1648, 0, 0, false}        // 28 disabled by product decision
};

typedef std::array<int, kChannelCount> IntPose;
typedef std::array<double, kChannelCount> DoublePose;
typedef std::array<bool, kChannelCount> ChannelMask;

static IntPose make_center_pose()
{
    IntPose pose;
    for (int i = 0; i < kChannelCount; ++i) pose[i] = kChannels[i].center;
    return pose;
}

static DoublePose make_center_double_pose()
{
    DoublePose pose;
    for (int i = 0; i < kChannelCount; ++i) pose[i] = kChannels[i].center;
    return pose;
}

static ChannelMask make_empty_mask()
{
    ChannelMask mask;
    mask.fill(false);
    return mask;
}

static double smoothstep(double t)
{
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

static long long elapsed_ms(TimePoint from, TimePoint to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

static int clamp_channel_pwm(int channel, int pwm, bool& clamped)
{
    if (channel < 0 || channel >= kChannelCount || !kChannels[channel].enabled) {
        return pwm;
    }
    int result = pwm;
    if (result < kChannels[channel].min_pwm) result = kChannels[channel].min_pwm;
    if (result > kChannels[channel].max_pwm) result = kChannels[channel].max_pwm;
    if (result != pwm) clamped = true;
    return result;
}

class RobotOutput {
public:
    virtual ~RobotOutput() {}
    virtual bool send(
        const std::vector<std::pair<unsigned char, unsigned short> >& requested,
        unsigned short move_time_ms) = 0;
};

class Lsc32Driver : public RobotOutput {
public:
    Lsc32Driver()
        : fd_(-1), stop_requested_(false), worker_started_(false),
          dropped_frames_(0) {}

    ~Lsc32Driver()
    {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            stop_requested_ = true;
            queue_.clear();
        }
        queue_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        close_port();
    }

    bool send(const std::vector<std::pair<unsigned char, unsigned short> >& requested,
              unsigned short move_time_ms) override
    {
        std::vector<std::pair<unsigned char, unsigned short> > servos;
        servos.reserve(requested.size());
        for (size_t i = 0; i < requested.size(); ++i) {
            int channel = requested[i].first;
            if (channel < 0 || channel >= kChannelCount || channel == kDisabledChannel ||
                !kChannels[channel].enabled) {
                continue;
            }
            bool clamped = false;
            int pwm = clamp_channel_pwm(channel, requested[i].second, clamped);
            servos.push_back(std::make_pair((unsigned char)channel, (unsigned short)pwm));
        }
        if (servos.empty()) return true;

        unsigned char count = (unsigned char)servos.size();
        unsigned char length = (unsigned char)(count * 3 + 5);
        std::vector<unsigned char> frame;
        frame.reserve(7 + servos.size() * 3);
        frame.push_back(0x55);
        frame.push_back(0x55);
        frame.push_back(length);
        frame.push_back(0x03);
        frame.push_back(count);
        frame.push_back((unsigned char)(move_time_ms & 0xFF));
        frame.push_back((unsigned char)((move_time_ms >> 8) & 0xFF));
        for (size_t i = 0; i < servos.size(); ++i) {
            frame.push_back(servos[i].first);
            frame.push_back((unsigned char)(servos[i].second & 0xFF));
            frame.push_back((unsigned char)((servos[i].second >> 8) & 0xFF));
        }

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!ensure_worker_locked()) return false;
            if (queue_.size() >= kMaxSerialTxQueue) {
                queue_.pop_front();
                ++dropped_frames_;
                if (dropped_frames_ == 1 || (dropped_frames_ % 100) == 0) {
                    std::cerr << "[ROBOT][SERIAL_QUEUE_DROP] dropped=" << dropped_frames_
                              << ", queued=" << queue_.size() << std::endl;
                }
            }
            queue_.push_back(std::move(frame));
        }
        queue_cv_.notify_one();
        return true;
    }

private:
    bool ensure_worker_locked()
    {
        if (worker_started_) return true;
        try {
            worker_ = std::thread(&Lsc32Driver::tx_worker, this);
        } catch (const std::exception& e) {
            std::cerr << "[ROBOT][SERIAL_ERROR] start tx worker failed: "
                      << e.what() << std::endl;
            return false;
        }
        worker_started_ = true;
        return true;
    }

    void tx_worker()
    {
        std::cout << "[ROBOT][SERIAL_TX_START] mode=nonblocking_queue, max_queue="
                  << kMaxSerialTxQueue << std::endl;
        while (true) {
            std::vector<unsigned char> frame;
            {
                std::unique_lock<std::mutex> lock(queue_mutex_);
                queue_cv_.wait(lock, [this]() {
                    return stop_requested_ || !queue_.empty();
                });
                if (stop_requested_) break;
                frame = std::move(queue_.front());
                queue_.pop_front();
            }
            (void)write_frame(frame);
        }
        std::cout << "[ROBOT][SERIAL_TX_STOP]" << std::endl;
    }

    bool write_frame(const std::vector<unsigned char>& frame)
    {
        if (frame.empty()) return true;
        if (!open_port()) return false;

        size_t offset = 0;
        while (offset < frame.size()) {
            ssize_t written = write(fd_, frame.data() + offset, frame.size() - offset);
            if (written > 0) {
                offset += (size_t)written;
                continue;
            }
            if (written < 0 && errno == EINTR) continue;
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd;
                pfd.fd = fd_;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                int rc;
                do {
                    rc = poll(&pfd, 1, kSerialWritePollMs);
                } while (rc < 0 && errno == EINTR);
                if (rc > 0 && (pfd.revents & POLLOUT)) continue;
                std::cerr << "[ROBOT][SERIAL_ERROR] write readiness timeout/error"
                          << ", queued_frame_bytes=" << frame.size() << std::endl;
            } else {
                std::cerr << "[ROBOT][SERIAL_ERROR] write failed: "
                          << strerror(errno) << std::endl;
            }
            close_port();
            return false;
        }
        return true;
    }

    bool open_port()
    {
        if (fd_ >= 0) return true;
        fd_ = open(kLsc32SerialDevice, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd_ < 0) {
            std::cerr << "[ROBOT][SERIAL_ERROR] open " << kLsc32SerialDevice
                      << " failed: " << strerror(errno) << std::endl;
            return false;
        }

        struct termios tty;
        memset(&tty, 0, sizeof(tty));
        if (tcgetattr(fd_, &tty) != 0) {
            std::cerr << "[ROBOT][SERIAL_ERROR] tcgetattr failed: " << strerror(errno) << std::endl;
            close_port();
            return false;
        }
        cfsetospeed(&tty, B115200);
        cfsetispeed(&tty, B115200);
        tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
        tty.c_cflag |= CLOCAL | CREAD;
        tty.c_cflag &= ~PARENB;
        tty.c_cflag &= ~CSTOPB;
#ifdef CRTSCTS
        tty.c_cflag &= ~CRTSCTS;
#endif
        tty.c_iflag = 0;
        tty.c_lflag = 0;
        tty.c_oflag = 0;
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;
        tcflush(fd_, TCIOFLUSH);
        if (tcsetattr(fd_, TCSANOW, &tty) != 0) {
            std::cerr << "[ROBOT][SERIAL_ERROR] tcsetattr failed: " << strerror(errno) << std::endl;
            close_port();
            return false;
        }
        std::cout << "[ROBOT][SERIAL_OPEN] device=" << kLsc32SerialDevice
                  << ", baud=115200, blocking=0" << std::endl;
        return true;
    }

    void close_port()
    {
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    int fd_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::vector<unsigned char> > queue_;
    std::thread worker_;
    bool stop_requested_;
    bool worker_started_;
    unsigned long long dropped_frames_;
};

struct BlinkFrame {
    int time_ms;
    int left_pwm;
    int right_pwm;
};

struct BlinkClip {
    std::string session_id;
    int total_duration_ms;
    std::vector<BlinkFrame> frames;
};

struct ExpressionChunk {
    std::string session_id;
    std::string emotion;
    std::string phase;
    int frame_ms;
    int n_frames;
    int frame_offset;
    std::vector<IntPose> frames;
};

static bool parse_blink_message(const nlohmann::json& msg, BlinkClip& out,
                                std::string& error, bool& clamped)
{
    try {
        if (!msg.is_object() || msg.value("type", std::string()) != "blink") {
            error = "not a blink object";
            return false;
        }
        out.session_id = msg.value("session_id", std::string());
        if (out.session_id.empty() || !msg.contains("n_frames") ||
            !msg["n_frames"].is_number_integer() ||
            !msg.contains("total_duration_ms") || !msg["total_duration_ms"].is_number_integer() ||
            !msg.contains("frames") || !msg["frames"].is_array()) {
            error = "missing session_id, n_frames, total_duration_ms, or frames";
            return false;
        }
        out.total_duration_ms = msg["total_duration_ms"].get<int>();
        if (out.total_duration_ms < 0 || out.total_duration_ms > 10000 || msg["frames"].empty() ||
            msg["frames"].size() > 1000) {
            error = "blink duration/frame count out of range";
            return false;
        }
        int previous_time = -1;
        out.frames.clear();
        out.frames.reserve(msg["frames"].size());
        for (size_t i = 0; i < msg["frames"].size(); ++i) {
            const nlohmann::json& frame = msg["frames"][i];
            if (!frame.is_array() || frame.size() != 3 ||
                !frame[0].is_number_integer() || !frame[1].is_number_integer() ||
                !frame[2].is_number_integer()) {
                error = "blink frame must be [time_ms,left_pwm,right_pwm]";
                return false;
            }
            BlinkFrame parsed;
            parsed.time_ms = frame[0].get<int>();
            if (parsed.time_ms < 0 || parsed.time_ms < previous_time ||
                parsed.time_ms > out.total_duration_ms) {
                error = "blink timestamps are not monotonic or exceed total_duration_ms";
                return false;
            }
            parsed.left_pwm = clamp_channel_pwm(6, frame[1].get<int>(), clamped);
            parsed.right_pwm = clamp_channel_pwm(7, frame[2].get<int>(), clamped);
            previous_time = parsed.time_ms;
            out.frames.push_back(parsed);
        }
        if (out.frames.front().time_ms != 0) {
            error = "blink timeline must start at 0ms";
            return false;
        }
        if (msg["n_frames"].get<int>() != (int)out.frames.size()) {
            error = "blink n_frames differs from actual frame count";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

static bool parse_expression_message(const nlohmann::json& msg, ExpressionChunk& out,
                                     std::string& error, bool& clamped)
{
    try {
        if (!msg.is_object() || msg.value("type", std::string()) != "expression") {
            error = "not an expression object";
            return false;
        }
        out.session_id = msg.value("session_id", std::string());
        out.emotion = msg.value("emotion", std::string());
        out.phase = msg.value("phase", std::string());
        if (out.session_id.empty() || out.emotion.empty() ||
            (out.phase != "in" && out.phase != "out") ||
            !msg.contains("frame_ms") || !msg["frame_ms"].is_number_integer() ||
            !msg.contains("n_frames") || !msg["n_frames"].is_number_integer() ||
            !msg.contains("frame_offset") || !msg["frame_offset"].is_number_integer() ||
            !msg.contains("frames") || !msg["frames"].is_array()) {
            error = "invalid expression metadata";
            return false;
        }
        out.frame_ms = msg["frame_ms"].get<int>();
        out.n_frames = msg["n_frames"].get<int>();
        out.frame_offset = msg["frame_offset"].get<int>();
        if (out.frame_ms <= 0 || out.frame_ms > 1000 || out.n_frames <= 0 ||
            out.n_frames > 1000 || out.frame_offset < 0 || msg["frames"].empty() ||
            msg["frames"].size() > kMaxExpressionFramesPerChunk ||
            out.frame_offset + (int)msg["frames"].size() > out.n_frames) {
            error = "expression frame range is invalid";
            return false;
        }
        out.frames.clear();
        out.frames.reserve(msg["frames"].size());
        for (size_t i = 0; i < msg["frames"].size(); ++i) {
            const nlohmann::json& values = msg["frames"][i];
            if (!values.is_array() || values.size() != kChannelCount) {
                error = "each expression frame must have exactly 29 channels";
                return false;
            }
            IntPose frame = make_center_pose();
            for (int channel = 0; channel < kChannelCount; ++channel) {
                if (!values[channel].is_number_integer()) {
                    error = "expression PWM values must be integers";
                    return false;
                }
                int pwm = values[channel].get<int>();
                if (channel != kDisabledChannel) {
                    pwm = clamp_channel_pwm(channel, pwm, clamped);
                }
                frame[channel] = pwm;
            }
            out.frames.push_back(frame);
        }
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

enum class EventType {
    Session,
    LipPose,
    LipRelease,
    Blink,
    Expression,
    ExpressionCancel
};

struct BehaviorEvent {
    EventType type;
    std::string session_id;
    IntPose lip_pose;
    ChannelMask lip_mask;
    int move_time_ms;
    BlinkClip blink;
    ExpressionChunk expression;

    BehaviorEvent() : type(EventType::Session), lip_pose(make_center_pose()),
                      lip_mask(make_empty_mask()), move_time_ms(0) {}
};

struct PhaseBuffer {
    bool initialized;
    int frame_ms;
    int n_frames;
    int received_count;
    std::vector<IntPose> frames;
    std::vector<unsigned char> received;

    PhaseBuffer() : initialized(false), frame_ms(0), n_frames(0), received_count(0) {}

    void reset()
    {
        initialized = false;
        frame_ms = 0;
        n_frames = 0;
        received_count = 0;
        frames.clear();
        received.clear();
    }

    bool complete() const { return initialized && received_count == n_frames; }

    bool matches(const ExpressionChunk& chunk) const
    {
        if (!initialized || frame_ms != chunk.frame_ms || n_frames != chunk.n_frames) return false;
        for (size_t i = 0; i < chunk.frames.size(); ++i) {
            int index = chunk.frame_offset + (int)i;
            if (index < 0 || index >= n_frames || !received[index] || frames[index] != chunk.frames[i]) {
                return false;
            }
        }
        return true;
    }

    // Returns false on metadata mismatch or conflicting duplicate.
    bool apply(const ExpressionChunk& chunk, bool& duplicate)
    {
        duplicate = false;
        if (!initialized) {
            initialized = true;
            frame_ms = chunk.frame_ms;
            n_frames = chunk.n_frames;
            received_count = 0;
            frames.assign(n_frames, make_center_pose());
            received.assign(n_frames, 0);
        }
        if (frame_ms != chunk.frame_ms || n_frames != chunk.n_frames) return false;

        bool all_duplicate = true;
        for (size_t i = 0; i < chunk.frames.size(); ++i) {
            int index = chunk.frame_offset + (int)i;
            if (index < 0 || index >= n_frames) return false;
            if (received[index]) {
                if (frames[index] != chunk.frames[i]) return false;
            } else {
                all_duplicate = false;
            }
        }
        if (all_duplicate) {
            duplicate = true;
            return true;
        }
        for (size_t i = 0; i < chunk.frames.size(); ++i) {
            int index = chunk.frame_offset + (int)i;
            if (!received[index]) {
                frames[index] = chunk.frames[i];
                received[index] = 1;
                ++received_count;
            }
        }
        return true;
    }
};

enum class ExpressionState {
    None,
    Assembling,
    PlayingIn,
    Holding,
    PlayingOut,
    Returning
};

struct ExpressionContext {
    bool exists;
    uint64_t token;
    std::string session_id;
    std::string emotion;
    PhaseBuffer in_phase;
    PhaseBuffer out_phase;
    ExpressionState state;
    TimePoint state_start;
    TimePoint hold_start;
    DoublePose pose;
    DoublePose return_from;
    ChannelMask mask;
    int last_key_index;

    ExpressionContext()
        : exists(false), token(0), state(ExpressionState::None),
          pose(make_center_double_pose()), return_from(make_center_double_pose()),
          mask(make_empty_mask()), last_key_index(-1) {}
};

enum class Owner {
    Neutral,
    Blink,
    Expression,
    Lip
};

static Owner select_owner_for_channel(int channel, bool lip_active,
                                      bool expression_active, bool blink_active)
{
    Owner owner = Owner::Neutral;
    if (blink_active && (channel == 6 || channel == 7)) owner = Owner::Blink;
    if (expression_active) owner = Owner::Expression;
    if (lip_active && channel >= 15 && channel <= 27) owner = Owner::Lip;
    return owner;
}

struct ChannelRuntime {
    bool initialized;
    int output_pwm;
    Owner owner;
    uint64_t owner_token;
    bool bridge_active;
    int bridge_from_pwm;
    int bridge_duration_ms;
    TimePoint bridge_start;

    ChannelRuntime()
        : initialized(false), output_pwm(0), owner(Owner::Neutral), owner_token(0),
          bridge_active(false), bridge_from_pwm(0), bridge_duration_ms(0) {}
};

class BehaviorEngine {
public:
    explicit BehaviorEngine(RobotOutput* output = nullptr)
        : running_(false), stop_requested_(false), expression_generation_(0),
          expression_finish_after_tick_(false), expression_finish_was_return_(false),
          lip_active_(false), lip_token_(0), lip_duration_ms_(kTickMs),
          blink_active_(false), blink_token_(0),
          blink_frame_index_(-1), blink_finish_after_tick_(false), tick_late_count_(0)
    {
        output_ = output ? output : &driver_;
        lip_from_ = make_center_double_pose();
        lip_target_ = make_center_double_pose();
        lip_current_ = make_center_double_pose();
        for (int i = 0; i < kChannelCount; ++i) channels_[i].output_pwm = kChannels[i].center;
    }

    ~BehaviorEngine() { stop(); }

    // Deterministic entry points used by the fake-clock/fake-output tests.
    void inject_for_test(const BehaviorEvent& event, TimePoint now)
    {
        process_event(event, now);
    }

    void tick_for_test(TimePoint now)
    {
        tick(now);
    }

    bool start()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) return true;
        stop_requested_ = false;
        try {
            worker_ = std::thread(&BehaviorEngine::run, this);
        } catch (const std::exception& e) {
            std::cerr << "[ROBOT][START_ERROR] " << e.what() << std::endl;
            return false;
        }
        running_ = true;
        return true;
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) return;
            stop_requested_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }

    void post(BehaviorEvent event)
    {
        start();
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= kMaxEventQueue) {
            if (event.type == EventType::LipPose) {
                for (std::deque<BehaviorEvent>::reverse_iterator it = queue_.rbegin();
                     it != queue_.rend(); ++it) {
                    if (it->type == EventType::LipPose) {
                        *it = event;
                        cv_.notify_one();
                        return;
                    }
                }
            }
            std::cerr << "[ROBOT][QUEUE_WARNING] event queue full; dropping oldest event" << std::endl;
            queue_.pop_front();
        }
        queue_.push_back(event);
        cv_.notify_one();
    }

private:
    bool expression_active() const
    {
        return expression_.state == ExpressionState::PlayingIn ||
               expression_.state == ExpressionState::Holding ||
               expression_.state == ExpressionState::PlayingOut ||
               expression_.state == ExpressionState::Returning;
    }

    void run()
    {
        std::cout << "[ROBOT][ENGINE_START] tick_ms=" << kTickMs
                  << ", priority=lip>expression>blink" << std::endl;
        TimePoint next_tick = Clock::now();
        while (true) {
            std::deque<BehaviorEvent> events;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_until(lock, next_tick, [this]() {
                    return stop_requested_ || !queue_.empty();
                });
                if (stop_requested_) break;
                events.swap(queue_);
            }

            TimePoint now = Clock::now();
            for (size_t i = 0; i < events.size(); ++i) process_event(events[i], now);

            now = Clock::now();
            if (now >= next_tick) {
                long long late = elapsed_ms(next_tick, now);
                if (late >= kTickMs) {
                    ++tick_late_count_;
                    if (tick_late_count_ == 1 || (tick_late_count_ % 100) == 0) {
                        std::cerr << "[ROBOT][TICK_LATE] late_ms=" << late
                                  << ", count=" << tick_late_count_ << std::endl;
                    }
                }
                tick(now);
                do {
                    next_tick += std::chrono::milliseconds(kTickMs);
                } while (next_tick <= now);
            }
        }
        std::cout << "[ROBOT][ENGINE_STOP]" << std::endl;
    }

    void process_event(const BehaviorEvent& event, TimePoint now)
    {
        switch (event.type) {
        case EventType::Session:
            if (session_id_ != event.session_id) {
                session_id_ = event.session_id;
                lip_active_ = false;
                blink_active_ = false;
                expression_ = ExpressionContext();
                expression_finish_after_tick_ = false;
                std::cout << "[ROBOT][SESSION] session_id=" << session_id_ << std::endl;
            }
            break;
        case EventType::LipPose:
            handle_lip_pose(event, now);
            break;
        case EventType::LipRelease:
            lip_active_ = false;
            std::cout << "[ROBOT][LIP_RELEASE] requested_ms=" << event.move_time_ms
                      << ", handoff_ms=" << kOwnerHandoffMs << std::endl;
            break;
        case EventType::Blink:
            handle_blink(event.blink, now);
            break;
        case EventType::Expression:
            handle_expression_chunk(event.expression, now);
            break;
        case EventType::ExpressionCancel:
            start_expression_return(now, "invalid_expression_chunk");
            break;
        }
    }

    void handle_lip_pose(const BehaviorEvent& event, TimePoint now)
    {
        if (lip_active_) sample_lip(now);
        bool was_active = lip_active_;
        if (!was_active) {
            ++lip_token_;
            for (int channel = 15; channel <= 27; ++channel) {
                lip_from_[channel] = event.lip_pose[channel];
                lip_current_[channel] = event.lip_pose[channel];
            }
        } else {
            lip_from_ = lip_current_;
        }
        for (int channel = 15; channel <= 27; ++channel) {
            if (event.lip_mask[channel]) lip_target_[channel] = event.lip_pose[channel];
        }
        lip_start_ = now;
        lip_duration_ms_ = std::max(kTickMs, event.move_time_ms);
        lip_active_ = true;
        if (!was_active) {
            std::cout << "[ROBOT][LIP_START] token=" << lip_token_ << std::endl;
        }
    }

    void handle_blink(const BlinkClip& clip, TimePoint now)
    {
        if (!clip.session_id.empty() && !session_id_.empty() && clip.session_id != session_id_) {
            std::cerr << "[ROBOT][BLINK_DROP] reason=session_mismatch" << std::endl;
            return;
        }
        if (expression_active() && (expression_.mask[6] || expression_.mask[7])) {
            std::cout << "[ROBOT][BLINK_DROP] reason=expression_owns_eyelids" << std::endl;
            return;
        }
        if (blink_active_) {
            std::cout << "[ROBOT][BLINK_DROP] reason=blink_already_active" << std::endl;
            return;
        }
        blink_clip_ = clip;
        blink_active_ = true;
        blink_start_ = now;
        blink_frame_index_ = -1;
        blink_finish_after_tick_ = false;
        ++blink_token_;
        std::cout << "[ROBOT][BLINK_START] token=" << blink_token_
                  << ", frames=" << blink_clip_.frames.size()
                  << ", duration_ms=" << blink_clip_.total_duration_ms << std::endl;
    }

    void reset_expression_for_new_action(const ExpressionChunk& chunk)
    {
        expression_ = ExpressionContext();
        expression_.exists = true;
        expression_.token = ++expression_generation_;
        expression_.session_id = chunk.session_id;
        expression_.emotion = chunk.emotion;
        expression_.state = ExpressionState::Assembling;
        expression_finish_after_tick_ = false;
        std::cout << "[ROBOT][EXPRESSION_NEW] token=" << expression_.token
                  << ", emotion=" << expression_.emotion << std::endl;
    }

    void start_expression_return(TimePoint now, const char* reason)
    {
        if (!expression_active()) {
            expression_ = ExpressionContext();
            expression_finish_after_tick_ = false;
            return;
        }
        expression_.return_from = expression_.pose;
        expression_.state = ExpressionState::Returning;
        expression_.state_start = now;
        expression_.last_key_index = -1;
        std::cerr << "[ROBOT][EXPRESSION_RETURN] reason=" << reason
                  << ", duration_ms=" << kExpressionTimeoutReturnMs << std::endl;
    }

    void handle_expression_chunk(const ExpressionChunk& chunk, TimePoint now)
    {
        if (!chunk.session_id.empty() && !session_id_.empty() && chunk.session_id != session_id_) {
            std::cerr << "[ROBOT][EXPRESSION_DROP] reason=session_mismatch" << std::endl;
            return;
        }

        if (chunk.phase == "in" && chunk.frame_offset == 0) {
            bool is_duplicate = expression_.exists &&
                expression_.state == ExpressionState::Assembling &&
                expression_.session_id == chunk.session_id && expression_.emotion == chunk.emotion &&
                expression_.in_phase.matches(chunk);
            if (is_duplicate) {
                std::cout << "[ROBOT][EXPRESSION_CHUNK_DUPLICATE] phase=in, offset=0" << std::endl;
                return;
            }
            if (expression_.exists && expression_.state == ExpressionState::Assembling &&
                expression_.session_id == chunk.session_id &&
                expression_.emotion == chunk.emotion && expression_.in_phase.initialized) {
                start_expression_return(now, "conflicting_duplicate_in_chunk");
                return;
            }
            if (!expression_.exists || expression_.state != ExpressionState::Assembling ||
                expression_.session_id != chunk.session_id || expression_.emotion != chunk.emotion ||
                expression_.in_phase.initialized) {
                reset_expression_for_new_action(chunk);
            }
        }

        if (!expression_.exists || expression_.session_id != chunk.session_id ||
            expression_.emotion != chunk.emotion) {
            std::cerr << "[ROBOT][EXPRESSION_DROP] reason=no_matching_single_expression" << std::endl;
            return;
        }

        PhaseBuffer& phase = (chunk.phase == "in") ? expression_.in_phase : expression_.out_phase;
        bool duplicate = false;
        if (!phase.apply(chunk, duplicate)) {
            start_expression_return(now, "conflicting_or_inconsistent_chunk");
            return;
        }
        if (duplicate) {
            std::cout << "[ROBOT][EXPRESSION_CHUNK_DUPLICATE] phase=" << chunk.phase
                      << ", offset=" << chunk.frame_offset << std::endl;
            return;
        }

        std::cout << "[ROBOT][EXPRESSION_CHUNK] token=" << expression_.token
                  << ", phase=" << chunk.phase
                  << ", offset=" << chunk.frame_offset
                  << ", received=" << phase.received_count << "/" << phase.n_frames << std::endl;

        if (chunk.phase == "in" && phase.complete() &&
            expression_.state == ExpressionState::Assembling) {
            start_expression_in(now);
        }
        if (chunk.phase == "out" && phase.complete() &&
            expression_.state == ExpressionState::Holding) {
            start_expression_out(now);
        }
    }

    void add_phase_to_expression_mask(const PhaseBuffer& phase)
    {
        if (!phase.complete()) return;
        for (int channel = 0; channel < kDisabledChannel; ++channel) {
            for (int frame = 0; frame < phase.n_frames; ++frame) {
                if (phase.frames[frame][channel] != kChannels[channel].center) {
                    expression_.mask[channel] = true;
                    break;
                }
            }
        }
        expression_.mask[kDisabledChannel] = false;
    }

    void start_expression_in(TimePoint now)
    {
        expression_.mask.fill(false);
        add_phase_to_expression_mask(expression_.in_phase);
        expression_.state = ExpressionState::PlayingIn;
        expression_.state_start = now;
        expression_.last_key_index = -1;
        for (int channel = 0; channel < kChannelCount; ++channel) {
            expression_.pose[channel] = expression_.in_phase.frames[0][channel];
        }
        if (blink_active_ && (expression_.mask[6] || expression_.mask[7])) {
            blink_active_ = false;
            std::cout << "[ROBOT][BLINK_PREEMPT] reason=expression_started" << std::endl;
        }
        std::cout << "[ROBOT][EXPRESSION_IN_START] token=" << expression_.token
                  << ", emotion=" << expression_.emotion << std::endl;
    }

    void start_expression_out(TimePoint now)
    {
        add_phase_to_expression_mask(expression_.out_phase);
        if (blink_active_ && (expression_.mask[6] || expression_.mask[7])) {
            blink_active_ = false;
            std::cout << "[ROBOT][BLINK_PREEMPT] reason=expression_out_started" << std::endl;
        }
        expression_.state = ExpressionState::PlayingOut;
        expression_.state_start = now;
        expression_.last_key_index = -1;
        std::cout << "[ROBOT][EXPRESSION_OUT_START] token=" << expression_.token
                  << ", emotion=" << expression_.emotion << std::endl;
    }

    bool sample_phase(const PhaseBuffer& phase, TimePoint start, TimePoint now,
                      DoublePose& pose, int& key_index)
    {
        long long elapsed = std::max(0LL, elapsed_ms(start, now));
        long long phase_duration = (long long)phase.n_frames * phase.frame_ms;
        if (elapsed >= phase_duration) {
            for (int channel = 0; channel < kChannelCount; ++channel) {
                pose[channel] = phase.frames.back()[channel];
            }
            key_index = phase.n_frames - 1;
            return true;
        }
        int index = std::min((int)(elapsed / phase.frame_ms), phase.n_frames - 1);
        for (int channel = 0; channel < kChannelCount; ++channel) {
            pose[channel] = phase.frames[index][channel];
        }
        key_index = index;
        return false;
    }

    void update_expression(TimePoint now)
    {
        if (expression_.state == ExpressionState::PlayingIn) {
            int key = -1;
            bool done = sample_phase(expression_.in_phase, expression_.state_start, now,
                                     expression_.pose, key);
            expression_.last_key_index = key;
            if (done) {
                expression_.state = ExpressionState::Holding;
                expression_.hold_start = now;
                std::cout << "[ROBOT][EXPRESSION_HOLD] token=" << expression_.token << std::endl;
                if (expression_.out_phase.complete()) start_expression_out(now);
            }
        } else if (expression_.state == ExpressionState::Holding) {
            if (expression_.out_phase.complete()) {
                start_expression_out(now);
            } else if (elapsed_ms(expression_.hold_start, now) >= kExpressionOutTimeoutMs) {
                start_expression_return(now, "out_timeout");
            }
        } else if (expression_.state == ExpressionState::PlayingOut) {
            int key = -1;
            bool done = sample_phase(expression_.out_phase, expression_.state_start, now,
                                     expression_.pose, key);
            expression_.last_key_index = key;
            if (done) {
                expression_finish_after_tick_ = true;
                expression_finish_was_return_ = false;
            }
        } else if (expression_.state == ExpressionState::Returning) {
            double ratio = (double)elapsed_ms(expression_.state_start, now) /
                           kExpressionTimeoutReturnMs;
            double eased = smoothstep(ratio);
            for (int channel = 0; channel < kChannelCount; ++channel) {
                expression_.pose[channel] = expression_.return_from[channel] +
                    (kChannels[channel].center - expression_.return_from[channel]) * eased;
            }
            if (ratio >= 1.0) {
                expression_finish_after_tick_ = true;
                expression_finish_was_return_ = true;
            }
        }
    }

    void sample_lip(TimePoint now)
    {
        if (!lip_active_) return;
        double ratio = (double)elapsed_ms(lip_start_, now) / lip_duration_ms_;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        for (int channel = 15; channel <= 27; ++channel) {
            lip_current_[channel] = lip_from_[channel] +
                (lip_target_[channel] - lip_from_[channel]) * ratio;
        }
    }

    bool update_blink(TimePoint now)
    {
        blink_finish_after_tick_ = false;
        if (!blink_active_) return false;
        long long elapsed = std::max(0LL, elapsed_ms(blink_start_, now));
        int new_index = blink_frame_index_;
        while (new_index + 1 < (int)blink_clip_.frames.size() &&
               blink_clip_.frames[new_index + 1].time_ms <= elapsed) {
            ++new_index;
        }
        bool advanced = new_index != blink_frame_index_;
        blink_frame_index_ = new_index;
        if (elapsed >= blink_clip_.total_duration_ms &&
            blink_frame_index_ == (int)blink_clip_.frames.size() - 1) {
            blink_finish_after_tick_ = true;
        }
        return advanced;
    }

    int bridge_duration(Owner old_owner, Owner new_owner) const
    {
        (void)old_owner;
        (void)new_owner;
        return kOwnerHandoffMs;
    }

    void tick(TimePoint now)
    {
        sample_lip(now);
        update_expression(now);
        bool blink_frame_advanced = update_blink(now);

        DoublePose desired = make_center_double_pose();
        std::array<Owner, kChannelCount> owners;
        std::array<uint64_t, kChannelCount> tokens;
        ChannelMask force_send = make_empty_mask();
        owners.fill(Owner::Neutral);
        tokens.fill(0);

        bool expr_active = expression_active();
        for (int channel = 0; channel < kDisabledChannel; ++channel) {
            bool expr_owns = expr_active && expression_.mask[channel];
            bool blink_owns = blink_active_ && blink_frame_index_ >= 0 &&
                              (channel == 6 || channel == 7);
            bool lip_owns = lip_active_ && channel >= 15 && channel <= 27;
            Owner owner = select_owner_for_channel(channel, lip_owns, expr_owns, blink_owns);
            owners[channel] = owner;
            if (owner == Owner::Blink) {
                const BlinkFrame& frame = blink_clip_.frames[blink_frame_index_];
                desired[channel] = (channel == 6) ? frame.left_pwm : frame.right_pwm;
                tokens[channel] = blink_token_;
                if (blink_frame_advanced) force_send[channel] = true;
            } else if (owner == Owner::Expression) {
                desired[channel] = expression_.pose[channel];
                tokens[channel] = expression_.token;
            } else if (owner == Owner::Lip) {
                desired[channel] = lip_current_[channel];
                tokens[channel] = lip_token_;
            }
        }

        std::vector<std::pair<unsigned char, unsigned short> > command;
        std::vector<std::pair<int, int> > pending_outputs;
        command.reserve(kDisabledChannel);
        pending_outputs.reserve(kDisabledChannel);

        for (int channel = 0; channel < kDisabledChannel; ++channel) {
            if (!kChannels[channel].enabled) continue;
            ChannelRuntime& runtime = channels_[channel];
            if (!runtime.initialized && owners[channel] == Owner::Neutral) continue;
            if (!runtime.initialized) {
                runtime.initialized = true;
                runtime.output_pwm = kChannels[channel].center;
                runtime.owner = Owner::Neutral;
                runtime.owner_token = 0;
            }

            if (runtime.owner != owners[channel] || runtime.owner_token != tokens[channel]) {
                int target = (int)std::lround(desired[channel]);
                int duration = bridge_duration(runtime.owner, owners[channel]);
                runtime.bridge_active = std::abs(runtime.output_pwm - target) >
                                        kOwnerHandoffDeadbandPwm;
                runtime.bridge_from_pwm = runtime.output_pwm;
                runtime.bridge_start = now;
                runtime.bridge_duration_ms = duration;
                runtime.owner = owners[channel];
                runtime.owner_token = tokens[channel];
            }

            int next_pwm = (int)std::lround(desired[channel]);
            if (runtime.bridge_active) {
                double ratio = (double)elapsed_ms(runtime.bridge_start, now) /
                               std::max(1, runtime.bridge_duration_ms);
                double eased = smoothstep(ratio);
                next_pwm = (int)std::lround(runtime.bridge_from_pwm +
                    (desired[channel] - runtime.bridge_from_pwm) * eased);
                if (ratio >= 1.0) runtime.bridge_active = false;
            }
            bool clamped = false;
            next_pwm = clamp_channel_pwm(channel, next_pwm, clamped);
            if (next_pwm != runtime.output_pwm || force_send[channel]) {
                command.push_back(std::make_pair((unsigned char)channel,
                                                 (unsigned short)next_pwm));
                pending_outputs.push_back(std::make_pair(channel, next_pwm));
            }
        }

        if (!command.empty()) {
            TimePoint tx_start = Clock::now();
            bool ok = output_->send(command, kTickMs);
            TimePoint tx_end = Clock::now();
            long long tx_ms = elapsed_ms(tx_start, tx_end);
            if (tx_ms >= kTickMs) {
                std::cerr << "[ROBOT][TX_SLOW] cost_ms=" << tx_ms
                          << ", channels=" << command.size() << std::endl;
            }
            if (ok) {
                for (size_t i = 0; i < pending_outputs.size(); ++i) {
                    channels_[pending_outputs[i].first].output_pwm = pending_outputs[i].second;
                }
            }
        }

        if (blink_finish_after_tick_) {
            blink_active_ = false;
            blink_finish_after_tick_ = false;
            std::cout << "[ROBOT][BLINK_END] token=" << blink_token_ << std::endl;
        }

        if (expression_finish_after_tick_) {
            uint64_t token = expression_.token;
            std::string emotion = expression_.emotion;
            bool was_return = expression_finish_was_return_;
            expression_ = ExpressionContext();
            expression_finish_after_tick_ = false;
            if (was_return) {
                std::cout << "[ROBOT][EXPRESSION_RETURN_END] token=" << token << std::endl;
            } else {
                std::cout << "[ROBOT][EXPRESSION_END] token=" << token
                          << ", emotion=" << emotion << std::endl;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<BehaviorEvent> queue_;
    std::thread worker_;
    bool running_;
    bool stop_requested_;

    std::string session_id_;
    Lsc32Driver driver_;
    RobotOutput* output_;
    ChannelRuntime channels_[kChannelCount];

    uint64_t expression_generation_;
    ExpressionContext expression_;
    bool expression_finish_after_tick_;
    bool expression_finish_was_return_;

    bool lip_active_;
    uint64_t lip_token_;
    DoublePose lip_from_;
    DoublePose lip_target_;
    DoublePose lip_current_;
    TimePoint lip_start_;
    int lip_duration_ms_;

    bool blink_active_;
    uint64_t blink_token_;
    BlinkClip blink_clip_;
    TimePoint blink_start_;
    int blink_frame_index_;
    bool blink_finish_after_tick_;
    unsigned long long tick_late_count_;
};

static BehaviorEngine& engine()
{
    static BehaviorEngine instance;
    return instance;
}

class FakeRobotOutput : public RobotOutput {
public:
    FakeRobotOutput() : fail_next(false) {}

    bool send(const std::vector<std::pair<unsigned char, unsigned short> >& requested,
              unsigned short move_time_ms) override
    {
        commands.push_back(requested);
        move_times.push_back(move_time_ms);
        if (fail_next) {
            fail_next = false;
            return false;
        }
        return true;
    }

    bool fail_next;
    std::vector<std::vector<std::pair<unsigned char, unsigned short> > > commands;
    std::vector<unsigned short> move_times;
};

static bool command_value(const std::vector<std::pair<unsigned char, unsigned short> >& command,
                          int channel, int& value)
{
    for (size_t i = 0; i < command.size(); ++i) {
        if ((int)command[i].first == channel) {
            value = command[i].second;
            return true;
        }
    }
    return false;
}

} // namespace

bool robot_behavior_start()
{
    return engine().start();
}

void robot_behavior_update_session(const std::string& session_id)
{
    BehaviorEvent event;
    event.type = EventType::Session;
    event.session_id = session_id;
    engine().post(event);
}

bool robot_behavior_handle_blink_json(const nlohmann::json& msg)
{
    BlinkClip clip;
    std::string error;
    bool clamped = false;
    if (!parse_blink_message(msg, clip, error, clamped)) {
        std::cerr << "[ROBOT][BLINK_REJECT] " << error << std::endl;
        return false;
    }
    if (clamped) {
        std::cerr << "[ROBOT][BLINK_WARNING] one or more PWM values were clamped" << std::endl;
    }
    BehaviorEvent event;
    event.type = EventType::Blink;
    event.blink = clip;
    engine().post(event);
    return true;
}

bool robot_behavior_handle_expression_json(const nlohmann::json& msg)
{
    ExpressionChunk chunk;
    std::string error;
    bool clamped = false;
    if (!parse_expression_message(msg, chunk, error, clamped)) {
        std::cerr << "[ROBOT][EXPRESSION_REJECT] " << error << std::endl;
        BehaviorEvent cancel;
        cancel.type = EventType::ExpressionCancel;
        engine().post(cancel);
        return false;
    }
    if (clamped) {
        std::cerr << "[ROBOT][EXPRESSION_WARNING] one or more PWM values were clamped"
                  << std::endl;
    }
    BehaviorEvent event;
    event.type = EventType::Expression;
    event.expression = chunk;
    engine().post(event);
    return true;
}

void robot_behavior_submit_lip_pose(
    const std::vector<std::pair<unsigned char, unsigned short> >& servos,
    int move_time_ms)
{
    BehaviorEvent event;
    event.type = EventType::LipPose;
    event.move_time_ms = move_time_ms;
    bool has_channel = false;
    bool any_clamped = false;
    for (size_t i = 0; i < servos.size(); ++i) {
        int channel = servos[i].first;
        if (channel < 15 || channel > 27) continue;
        bool clamped = false;
        event.lip_pose[channel] = clamp_channel_pwm(channel, servos[i].second, clamped);
        event.lip_mask[channel] = true;
        has_channel = true;
        any_clamped = any_clamped || clamped;
    }
    if (!has_channel) {
        std::cerr << "[ROBOT][LIP_REJECT] pose contains no channels in 15..27" << std::endl;
        return;
    }
    if (any_clamped) {
        std::cerr << "[ROBOT][LIP_WARNING] one or more PWM values were clamped" << std::endl;
    }
    engine().post(event);
}

void robot_behavior_release_lip(int return_time_ms)
{
    BehaviorEvent event;
    event.type = EventType::LipRelease;
    event.move_time_ms = return_time_ms;
    engine().post(event);
}

bool robot_behavior_run_self_tests()
{
    bool ok = true;
    if (kChannels[28].enabled) ok = false;
    if (kChannels[15].min_pwm != 1050 || kChannels[15].max_pwm != 1212) ok = false;
    if (select_owner_for_channel(15, true, true, false) != Owner::Lip) ok = false;
    if (select_owner_for_channel(6, false, true, true) != Owner::Expression) ok = false;
    if (select_owner_for_channel(6, true, false, true) != Owner::Blink) ok = false;

    nlohmann::json blink_frames = nlohmann::json::array();
    for (int i = 0; i < 42; ++i) {
        int left = (i == 0) ? 1470 : 1500;
        int right = (i == 0) ? 1478 : 1500;
        blink_frames.push_back(nlohmann::json::array({i * 10, left, right}));
    }
    nlohmann::json blink = {
        {"type", "blink"}, {"session_id", "test"}, {"total_duration_ms", 410},
        {"n_frames", 42}, {"frames", blink_frames}
    };
    BlinkClip parsed_blink;
    std::string error;
    bool clamped = false;
    if (!parse_blink_message(blink, parsed_blink, error, clamped) ||
        parsed_blink.frames.size() != 42 ||
        parsed_blink.frames[40].left_pwm != parsed_blink.frames[41].left_pwm) {
        ok = false;
    }

    nlohmann::json invalid_blink = blink;
    invalid_blink["frames"][2][0] = 5;
    BlinkClip rejected_blink;
    error.clear();
    clamped = false;
    if (parse_blink_message(invalid_blink, rejected_blink, error, clamped)) ok = false;

    nlohmann::json frame = nlohmann::json::array();
    for (int i = 0; i < kChannelCount; ++i) frame.push_back(kChannels[i].center);
    nlohmann::json expression = {
        {"type", "expression"}, {"session_id", "test"}, {"emotion", "happy"},
        {"phase", "in"}, {"frame_ms", 40}, {"n_frames", 1},
        {"frame_offset", 0}, {"frames", nlohmann::json::array({frame})}
    };
    ExpressionChunk parsed_expression;
    error.clear();
    clamped = false;
    if (!parse_expression_message(expression, parsed_expression, error, clamped) ||
        parsed_expression.frames.size() != 1 || parsed_expression.frames[0][28] != 1648) {
        ok = false;
    }

    // Five chunks assemble one 20-frame phase. Identical retransmission is
    // accepted, while a conflicting retransmission rejects the phase.
    PhaseBuffer phase_buffer;
    ExpressionChunk chunk_template;
    chunk_template.session_id = "test";
    chunk_template.emotion = "happy";
    chunk_template.phase = "in";
    chunk_template.frame_ms = 40;
    chunk_template.n_frames = 20;
    ExpressionChunk first_chunk;
    for (int offset = 0; offset < 20; offset += 4) {
        ExpressionChunk chunk = chunk_template;
        chunk.frame_offset = offset;
        for (int i = 0; i < 4; ++i) {
            IntPose pose = make_center_pose();
            pose[0] += offset + i;
            chunk.frames.push_back(pose);
        }
        bool duplicate = false;
        if (!phase_buffer.apply(chunk, duplicate) || duplicate) ok = false;
        if (offset == 0) first_chunk = chunk;
    }
    if (!phase_buffer.complete()) ok = false;
    bool duplicate = false;
    if (!phase_buffer.apply(first_chunk, duplicate) || !duplicate) ok = false;
    ExpressionChunk conflicting = first_chunk;
    conflicting.frames[0][0] += 1;
    duplicate = false;
    if (phase_buffer.apply(conflicting, duplicate)) ok = false;

    const TimePoint t0(std::chrono::milliseconds(1000));

    // Fake-clock/fake-output blink playback, including a repeated frame.
    FakeRobotOutput blink_output;
    BehaviorEngine blink_engine(&blink_output);
    BehaviorEvent blink_event;
    blink_event.type = EventType::Blink;
    blink_event.blink = parsed_blink;
    blink_engine.inject_for_test(blink_event, t0);
    for (int i = 0; i < 42; ++i) {
        blink_engine.tick_for_test(t0 + std::chrono::milliseconds(i * 10));
    }
    if (blink_output.commands.size() != 42) ok = false;
    for (size_t i = 0; i < blink_output.commands.size(); ++i) {
        int ignored = 0;
        if (command_value(blink_output.commands[i], 28, ignored)) ok = false;
        if (blink_output.move_times[i] != kTickMs) ok = false;
    }

    FakeRobotOutput late_output;
    BehaviorEngine late_engine(&late_output);
    late_engine.inject_for_test(blink_event, t0);
    late_engine.tick_for_test(t0);
    late_engine.tick_for_test(t0 + std::chrono::milliseconds(200));
    if (late_output.commands.size() != 2) ok = false; // no 19-frame backlog

    // Per-channel arbitration: expression owns eyelids while lip owns mouth.
    FakeRobotOutput arbitration_output;
    BehaviorEngine arbitration_engine(&arbitration_output);
    ExpressionChunk one_frame_expression;
    one_frame_expression.session_id = "test";
    one_frame_expression.emotion = "happy";
    one_frame_expression.phase = "in";
    one_frame_expression.frame_ms = 40;
    one_frame_expression.n_frames = 1;
    one_frame_expression.frame_offset = 0;
    IntPose expression_pose = make_center_pose();
    expression_pose[6] = 1570;
    expression_pose[15] = 1120;
    one_frame_expression.frames.push_back(expression_pose);

    BehaviorEvent expression_event;
    expression_event.type = EventType::Expression;
    expression_event.expression = one_frame_expression;
    arbitration_engine.inject_for_test(expression_event, t0);
    arbitration_engine.inject_for_test(blink_event, t0); // expression drops it

    BehaviorEvent lip_event;
    lip_event.type = EventType::LipPose;
    lip_event.move_time_ms = 10;
    lip_event.lip_mask[15] = true;
    lip_event.lip_pose[15] = 1190;
    arbitration_engine.inject_for_test(lip_event, t0);
    arbitration_engine.tick_for_test(t0);
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(60));
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(120));

    int eyelid_value = 0;
    int mouth_value = 0;
    if (arbitration_output.commands.empty() ||
        !command_value(arbitration_output.commands.back(), 6, eyelid_value) ||
        !command_value(arbitration_output.commands.back(), 15, mouth_value) ||
        eyelid_value != 1570 || mouth_value != 1190) {
        ok = false;
    }

    // Releasing lip bridges back to the expression's current mouth pose.
    BehaviorEvent release_event;
    release_event.type = EventType::LipRelease;
    release_event.move_time_ms = 120;
    arbitration_engine.inject_for_test(release_event, t0 + std::chrono::milliseconds(200));
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(200));
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(320));
    mouth_value = 0;
    if (arbitration_output.commands.empty() ||
        !command_value(arbitration_output.commands.back(), 15, mouth_value) ||
        mouth_value != 1120) {
        ok = false;
    }

    // Missing out phase: 3000ms hold timeout + 300ms smooth neutral return.
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(3060));
    arbitration_engine.tick_for_test(t0 + std::chrono::milliseconds(3360));
    eyelid_value = 0;
    mouth_value = 0;
    if (arbitration_output.commands.empty() ||
        !command_value(arbitration_output.commands.back(), 6, eyelid_value) ||
        !command_value(arbitration_output.commands.back(), 15, mouth_value) ||
        eyelid_value != kChannels[6].center || mouth_value != kChannels[15].center) {
        ok = false;
    }

    // A complete out phase plays its original 40ms frames and releases the
    // expression after the final frame has held for one frame interval.
    FakeRobotOutput out_output;
    BehaviorEngine out_engine(&out_output);
    ExpressionChunk in_phase;
    in_phase.session_id = "test";
    in_phase.emotion = "happy";
    in_phase.phase = "in";
    in_phase.frame_ms = 40;
    in_phase.n_frames = 2;
    in_phase.frame_offset = 0;
    IntPose neutral_pose = make_center_pose();
    IntPose target_pose = neutral_pose;
    target_pose[6] = 1570;
    in_phase.frames.push_back(neutral_pose);
    in_phase.frames.push_back(target_pose);
    ExpressionChunk out_phase = in_phase;
    out_phase.phase = "out";
    out_phase.frames.clear();
    out_phase.frames.push_back(target_pose);
    out_phase.frames.push_back(neutral_pose);
    BehaviorEvent in_event;
    in_event.type = EventType::Expression;
    in_event.expression = in_phase;
    BehaviorEvent out_event;
    out_event.type = EventType::Expression;
    out_event.expression = out_phase;
    out_engine.inject_for_test(in_event, t0);
    out_engine.inject_for_test(out_event, t0);
    for (int i = 0; i <= 4; ++i) {
        out_engine.tick_for_test(t0 + std::chrono::milliseconds(i * 40));
    }
    eyelid_value = 0;
    if (out_output.commands.size() != 2 ||
        !command_value(out_output.commands[0], 6, eyelid_value) || eyelid_value != 1570 ||
        !command_value(out_output.commands[1], 6, eyelid_value) ||
        eyelid_value != kChannels[6].center) {
        ok = false;
    }
    out_engine.inject_for_test(blink_event, t0 + std::chrono::milliseconds(170));
    out_engine.tick_for_test(t0 + std::chrono::milliseconds(170));
    if (out_output.commands.size() != 3) ok = false;

    // A session/generation change cancels the old expression and uses the
    // normal ownership bridge back to neutral.
    FakeRobotOutput session_output;
    BehaviorEngine session_engine(&session_output);
    session_engine.inject_for_test(expression_event, t0);
    session_engine.tick_for_test(t0);
    session_engine.tick_for_test(t0 + std::chrono::milliseconds(120));
    BehaviorEvent session_event;
    session_event.type = EventType::Session;
    session_event.session_id = "next-session";
    session_engine.inject_for_test(session_event, t0 + std::chrono::milliseconds(200));
    session_engine.tick_for_test(t0 + std::chrono::milliseconds(200));
    session_engine.tick_for_test(t0 + std::chrono::milliseconds(320));
    eyelid_value = 0;
    if (session_output.commands.empty() ||
        !command_value(session_output.commands.back(), 6, eyelid_value) ||
        eyelid_value != kChannels[6].center) {
        ok = false;
    }

    // Failed hardware output is retried because committed pose is unchanged.
    FakeRobotOutput retry_output;
    BehaviorEngine retry_engine(&retry_output);
    retry_engine.inject_for_test(lip_event, t0);
    retry_engine.tick_for_test(t0);
    retry_output.fail_next = true;
    retry_engine.tick_for_test(t0 + std::chrono::milliseconds(120));
    retry_engine.tick_for_test(t0 + std::chrono::milliseconds(130));
    if (retry_output.commands.size() != 2) ok = false;
    for (size_t i = 0; i < retry_output.commands.size(); ++i) {
        int value = 0;
        if (!command_value(retry_output.commands[i], 15, value) || value != 1190) ok = false;
    }

    const FakeRobotOutput* outputs[] = {
        &blink_output, &late_output, &arbitration_output,
        &out_output, &session_output, &retry_output
    };
    for (size_t i = 0; i < sizeof(outputs) / sizeof(outputs[0]); ++i) {
        for (size_t j = 0; j < outputs[i]->commands.size(); ++j) {
            int ignored = 0;
            if (command_value(outputs[i]->commands[j], kDisabledChannel, ignored)) ok = false;
        }
    }

    std::cout << "[ROBOT_TEST] " << (ok ? "PASS" : "FAIL") << std::endl;
    return ok;
}
