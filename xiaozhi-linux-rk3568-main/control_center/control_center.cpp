// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (c) 2008-2023 100askTeam : Dongshan WEI <weidongshan@100ask.net> 
 * Discourse:  https://forums.100ask.net
 */
 
/*  Copyright (C) 2008-2023 深圳百问网科技有限公司
 *  All rights reserved
 *
 * 免责声明: 百问网编写的文档, 仅供学员学习使用, 可以转发或引用(请保留作者信息),禁止用于商业用途！
 * 免责声明: 百问网编写的程序, 用于商业用途请遵循GPL许可, 百问网不承担任何后果！
 * 
 * 本程序遵循GPL V3协议, 请遵循协议
 * 百问网学习平台   : https://www.100ask.net
 * 百问网交流社区   : https://forums.100ask.net
 * 百问网官方B站    : https://space.bilibili.com/275908810
 * 本程序所用开发板 : Linux开发板
 * 百问网官方淘宝   : https://100ask.taobao.com
 * 联系我们(E-mail) : weidongshan@100ask.net
 *
 *          版权所有，盗版必究。
 *  
 * 修改历史     版本号           作者        修改内容
 *-----------------------------------------------------
 * 2025.03.20      v01         百问科技      创建文件
 *-----------------------------------------------------
 */
#include <websocketpp/config/asio_client.hpp>
#include <websocketpp/client.hpp>

#include <iostream>
#include <fstream>
#include <vector>
#include <algorithm>
#include <dirent.h>
#include <random>
#include <sstream>
#include <iomanip>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>
#include <map>
#include <deque>
#include <unistd.h>

// Include nlohmann/json library
#include "json.hpp"
#include "websocket_client.h"
#include "http.h"
#include "ipc_udp.h"
#include "uuid.h"
#include "mcp_client.h"
#include "robot_behavior.h"

#include "cfg.h"

using json = nlohmann::json;
static std::atomic<int> g_audio_upload_enable(1);
static std::atomic<int> g_listen_resume_generation(0);
static std::mutex g_listen_resume_mutex;
static std::string g_session_id;

typedef enum ListeningMode {
    kListeningModeAutoStop,
    kListeningModeManualStop,
    kListeningModeAlwaysOn // 需要 AEC 支持
} ListeningMode;

// 定义设备状态枚举类型
typedef enum DeviceState {
    kDeviceStateUnknown,
    kDeviceStateStarting,
    kDeviceStateWifiConfiguring,
    kDeviceStateIdle,
    kDeviceStateConnecting,
    kDeviceStateListening,
    kDeviceStateSpeaking,
    kDeviceStateUpgrading,
    kDeviceStateActivating,
    kDeviceStateFatalError
} DeviceState;

static p_ipc_endpoint_t g_ipc_ep_audio;
static p_ipc_endpoint_t g_ipc_ep_ui;
static std::atomic<DeviceState> g_device_state(kDeviceStateUnknown);

static void set_device_state(DeviceState state)
{
    g_device_state.store(state);
}

static void send_device_state(void)
{
    std::string stateString = "{\"state\":" +
        std::to_string((int)g_device_state.load()) + "}";
    g_ipc_ep_ui->send(g_ipc_ep_ui, stateString.data(), stateString.size());
}

static void send_stt(const std::string& text)
{
    if (!g_ipc_ep_ui) {
        std::cerr << "Error: g_ipc_ep_ui is nullptr" << std::endl;
        return;
    }

    try {
        json j;
        j["text"] = text;
        std::string textString = j.dump();
        g_ipc_ep_ui->send(g_ipc_ep_ui, textString.data(), textString.size());
    } catch (const std::exception& e) {
        std::cerr << "Error creating JSON string: " << e.what() << std::endl;
    }
}


// ================= Lip-sync debug log helpers begin =================
// 只打印和“音频-动作同步”有关的关键时间点。
// t_ms 使用 steady_clock 的毫秒值，不是系统日期时间；它适合用来比较日志前后间隔。
static long long lip_time_ms(std::chrono::steady_clock::time_point tp)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

static long long lip_now_ms()
{
    return lip_time_ms(std::chrono::steady_clock::now());
}

static long long lip_delta_ms(std::chrono::steady_clock::time_point from,
                              std::chrono::steady_clock::time_point to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

static void lip_log_event(const char* tag, const std::string& msg)
{
    std::cout << "[LIP][" << tag << "][t_ms=" << lip_now_ms() << "] " << msg << std::endl;
}
// ================= Lip-sync debug log helpers end =================

// Lip-sync servo hooks. 服务器下发 servo JSON 由 control_center 解析；
// 二进制 Opus 下行到达时，用作嘴型播放的音频时钟起点。
static void lip_sync_on_audio_packet(size_t packet_size,
                                      std::chrono::steady_clock::time_point audio_rx_tp,
                                      std::chrono::steady_clock::time_point audio_feed_done_tp);
static void lip_sync_cache_downlink_audio_packet(const char *buffer, size_t size,
                                                 std::chrono::steady_clock::time_point audio_rx_tp);
static void enqueue_servo_segment_by_index(int seg_index);
static void lip_sync_on_tts_start();
static void lip_sync_on_sentence_start(int seg_index);
static void lip_sync_on_tts_stop();

static void process_opus_data_downloaded(const char *buffer, size_t size)
{
#if 0
    std::cout << "Received opus data: " << size << " bytes" << std::endl;
    static int file_number = 1;
    char filename[20];
    snprintf(filename, sizeof(filename), "test%03d.opus", file_number);
    FILE *file = fopen(filename, "wb");
    if (file) {
        fwrite(buffer, 1, size, file);
        fclose(file);
        file_number++;
    } else {
        fprintf(stderr, "Failed to open file %s for writing\n", filename);
    }
#endif
    // V10 动态缓冲加动作提前版：收到服务器下行 Opus 后，不立刻转给 sound_app。
    // 先缓存第一包音频；当该句对应的动作段缓存完整后，再把这包音频喂给 sound_app，
    // 同时触发对应动作。后续句子如果动作没准备好，会暂停音频回放等待动作，不再使用固定 2 秒。
    std::chrono::steady_clock::time_point audio_rx_tp = std::chrono::steady_clock::now();
    lip_sync_cache_downlink_audio_packet(buffer, size, audio_rx_tp);
}

static void send_start_listening_req_for_session(ListeningMode mode,
                                                 const std::string& session_id)
{
    std::string startString = "{\"session_id\":\"" + session_id + "\"";

    startString += ",\"type\":\"listen\",\"state\":\"start\"";

    if (mode == kListeningModeAutoStop) {
        startString += ",\"mode\":\"auto\"}";
    } else if (mode == kListeningModeManualStop) {
        startString += ",\"mode\":\"manual\"}";
    } else if (mode == kListeningModeAlwaysOn) {
        startString += ",\"mode\":\"realtime\"}";
    }

    try {
        //c->send(hdl, startString, websocketpp::frame::opcode::text);
        websocket_send_text(startString.data(), startString.size());
        // std::cout << "Send: " << startString << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }     
}

static void send_start_listening_req(ListeningMode mode)
{
    send_start_listening_req_for_session(mode, g_session_id);
}

// Keep the historical two-second acoustic guard without blocking the
// WebSocket receive thread. A newer TTS start invalidates an older timer.
static void cancel_delayed_listen_resume()
{
    std::lock_guard<std::mutex> lock(g_listen_resume_mutex);
    g_listen_resume_generation.fetch_add(1);
}

static void schedule_delayed_listen_resume()
{
    int generation = 0;
    const std::string session_id = g_session_id;
    {
        std::lock_guard<std::mutex> lock(g_listen_resume_mutex);
        generation = g_listen_resume_generation.fetch_add(1) + 1;
    }
    std::thread([generation, session_id]() {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::lock_guard<std::mutex> lock(g_listen_resume_mutex);
        if (g_listen_resume_generation.load() != generation) {
            return;
        }

        send_start_listening_req_for_session(kListeningModeAutoStop, session_id);
        set_device_state(kDeviceStateListening);
        send_device_state();
        g_audio_upload_enable.store(1);
    }).detach();
}

static void process_hello_json(const char *buffer, size_t size)
{
    cancel_delayed_listen_resume();
    json j = json::parse(buffer);
    int sample_rate = j["audio_params"]["sample_rate"];
    int channels = j["audio_params"]["channels"];
    std::cout << "Received valid 'hello' message with sample_rate: " << sample_rate << " and channels: " << channels << std::endl;     

    g_session_id = j["session_id"];
    mcp_client_update_session(g_session_id);
    robot_behavior_update_session(g_session_id);

    std::string desc = R"(
    {"session_id":"","type":"iot","update":true,"descriptors":[{"name":"Speaker","description":"扬声器","properties":{"volume":{"description":"当前音量值","type":"number"}},"methods":{"SetVolume":{"description":"设置音量","parameters":{"volume":{"description":"0到100之间的整数","type":"number"}}}}}]}
    )";

    // Send the new message              
    try {
        //c->send(hdl, desc, websocketpp::frame::opcode::text);
        websocket_send_text(desc.data(), desc.size());
        // std::cout << "Send: " << desc << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }

    std::string desc2 = R"(
    {"session_id":"","type":"iot","update":true,"descriptors":[{"name":"Backlight","description":"屏幕背光","properties":{"brightness":{"description":"当前亮度百分比","type":"number"}},"methods":{"SetBrightness":{"description":"设置亮度","parameters":{"brightness":{"description":"0到100之间的整数","type":"number"}}}}}]}
)";

    // Send the new message
      
    try {
        //c->send(hdl, desc2, websocketpp::frame::opcode::text);
        websocket_send_text(desc2.data(), desc2.size());
        // std::cout << "Send: " << desc2 << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }	

    std::string desc3 = R"(
    {"session_id":"","type":"iot","update":true,"descriptors":[{"name":"Battery","description":"电池管理","properties":{"level":{"description":"当前电量百分比","type":"number"},"charging":{"description":"是否充电中","type":"boolean"}},"methods":{}}]}
)";

    // Send the new message
      
    try {
        //c->send(hdl, desc3, websocketpp::frame::opcode::text);
        websocket_send_text(desc3.data(), desc3.size());
        // std::cout << "Send: " << desc3 << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }			

    std::string startString = R"(
        {"session_id":"","type":"listen","state":"start","mode":"auto"}
    )";
    
    try {
        //c->send(hdl, startString, websocketpp::frame::opcode::text);
        websocket_send_text(startString.data(), startString.size());
        // std::cout << "Send: " << startString << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }            

    std::string state = R"(
        {"session_id":"","type":"iot","update":true,"states":[{"name":"Speaker","state":{"volume":80}},{"name":"Backlight","state":{"brightness":75}},{"name":"Battery","state":{"level":0,"charging":false}}]}
    )";
    
    g_audio_upload_enable.store(1);

    try {
        //c->send(hdl, state, websocketpp::frame::opcode::text);
        websocket_send_text(state.data(), state.size());
        // std::cout << "Send: " << state << std::endl;
    } catch (const websocketpp::lib::error_code& e) {
        std::cout << "Error sending message: " << e << " (" << e.message() << ")" << std::endl;
    }
}


// ================= LSC32 lip-sync servo control begin =================
// 服务端分块协议：
// {
//   "type":"servo", "session_id":"...", "seg_index":7,
//   "fps":10, "dof":13, "frame_ms":100,
//   "n_frames":47,          // 当前已知累计帧数：流式过程中会增长，不代表最终总长度
//   "frame_offset":12,      // 当前块第一帧在整段内的下标
//   "commands":[[...13 floats...], ...] // 当前块帧数，通常 <= 6
// }
//
// 当前同步策略 V7：实时边播边动 + 关键时间点追踪版，借鉴 V4 已验证的“同一起点”思路。
// 1. 服务器二进制 TTS Opus：收到后立刻转给 sound_app 播放，不再等 stop。
// 2. servo JSON：只缓存，不立即播放。
// 3. tts sentence_start：只记录本句 seg_index，不马上动。
// 4. sentence_start 之后的第一包音频到达时，把该 seg_index 入队播放动作。
//    这样动作起点尽量贴近“开始喂音频给 sound_app”的时刻，类似 V4 缓存回放的起点。
// 5. 队列线程一句一句播放；新 sentence 和 tts stop 都不直接打断当前动作。
// 6. 播放节奏贴近 playback_commands.py：绝对时间调度、move_time=frame_ms。

struct LipServoConfig {
    int index;              // commands 每帧里的下标：0~12
    unsigned char id;       // LSC32 舵机 ID：15~27
    int min_pwm;            // 最小 PWM
    int max_pwm;            // 最大 PWM
    int home_pwm;           // 归位 PWM
    const char* name;       // 注释说明
};

// facesetD 采集脚本使用每个舵机自己的 points/pwms 点位表，不能再使用 val*180。
// 下面常量保留是为了兼容旧代码引用；facesetD 映射不再使用它。
static const int kLipMaxRange = 180;

// 动作启动延迟。V8 使用 2000ms 流式缓冲后的“音频包喂给 sound_app”作为动作起点，所以这里保持 0ms。
// 如果实测动作明显早于声音，再小幅调到 60/100/150。
static const int kLipSyncStartDelayMs = 150;

// 动作提前量：如果音频结束后动作还在动，说明动作整体略滞后。
// 这里先让动作在对应音频第一包真正喂给 sound_app 前提前启动 120ms。
// 若看到嘴先动太明显，可改为 60/80；若仍然动作落后，可改为 150/200。
static const int kActionLeadBeforeAudioMs = 0;

// 播放速度系数：>1 会把动作整体拉长，<1 会让动作整体加快。
// 0.90 表示服务端 100ms 一帧，实际约 90ms 一帧，用来解决“音频结束后动作还没播完”。
static const double kServoPlaybackSpeedScale =1.00;

// 舵机移动时间系数：只影响 LSC32 内部插值速度，不增加串口包数量。
// 这一版先贴近 playback_commands.py：move_time = frame_ms × 1.0。
// 如果动作发硬，再调到 1.2/1.4。
static const double kServoMoveTimeScale = 1.0;

static const char* kLipSyncVersionTag = "LIPSYNC_STREAMING_SERVO_V13_FACESETD_MAPPING_ONLY";

// 模型输出 idx 顺序 -> 舵机 ID 与安全范围。来自已验证 playback_commands.py。
static std::vector<LipServoConfig> g_lip_servo_map = {
    // index, id, min_pwm, max_pwm, home_pwm, name
    // min/max/home 更新为 collect_facesetD.py 的点位范围；真正映射见 normalized_to_pwm() 分段插值。
    {0,  15, 1110, 1212, 1085, "上嘴唇中间(前后)"},
    {1,  16, 1640, 1640, 1640, "上嘴唇中间(上下)"},
    {2,  17, 1985, 2109, 2041, "下嘴唇中间(前后)"},
    {3,  18, 1430, 1430, 1430, "下嘴唇中间(上下)"},
    {4,  19, 1001, 1050, 1025, "上嘴唇左边(前后)"},
    {5,  20, 1891, 1940, 1915, "上嘴唇右边(前后)"},
    {6,  21, 1354, 1516, 1385, "下嘴唇左边(上下)"},
    {7,  22, 1498, 1660, 1629, "下嘴唇右边(上下)"},
    {8,  23, 1416, 1637, 1638, "左嘴角(前后收缩)"},
    {9,  24, 1761, 2031, 1959, "左嘴角(上下)"},
    {10, 25, 1392, 1613, 1391, "右嘴角(前后收缩)"},
    {11, 26, 1058, 1328, 1130, "右边嘴角(上下)"},
    {12, 27, 1505, 1685, 1567, "下巴上下"}
};

struct ServoSegment {
    std::string session_id;
    int seg_index;
    int fps;
    int dof;
    int frame_ms;
    int n_frames;
    bool n_frames_known;      // true: 收到过 n_frames；注意：本协议里 n_frames 是 running total，不代表 final。
    bool final_received;      // true: 服务端明确声明本段结束；如果服务端不发 final，则靠 idle 超时结束。
    std::chrono::steady_clock::time_point last_rx_tp;
    bool last_rx_tp_valid;
    std::vector<std::vector<double> > frames;
    std::vector<int> received;

    ServoSegment()
        : seg_index(-1), fps(10), dof(13), frame_ms(100), n_frames(0),
          n_frames_known(false), final_received(false), last_rx_tp_valid(false) {}
};

static std::map<int, ServoSegment> g_servo_segments;
static std::mutex g_servo_segments_mutex;

// 实时口型同步：音频时间轴优先。
 // 新一句动作触发时，如果上一句动作还没播完，需要立刻软切换到新句动作。
 // 否则动作会排队积压，出现“音频结束了动作还在执行”。
static std::deque<int> g_pending_servo_seg_queue;
static bool g_servo_queue_worker_running = false;
static bool g_tts_stop_seen = false;
static int g_active_seg_index = -1;

// 播放令牌：每次新句动作触发时递增。
// 正在播放的动作线程检测到令牌变化后，会在当前帧结束/下一个检查点退出。
static std::atomic<int> g_servo_play_token(0);

// V6 实时触发状态：sentence_start 只记录当前句子的 seg_index，
// 等该句后第一包 Opus 音频真正到达并被送给 sound_app 时，再启动对应动作。
static bool g_realtime_tts_active = false;
static int g_realtime_pending_seg_index = -1;
static bool g_realtime_wait_first_audio_for_sentence = false;

// 关键时间点追踪。全部使用 steady_clock，仅用于比较间隔。
static std::chrono::steady_clock::time_point g_tts_start_tp;
static std::chrono::steady_clock::time_point g_sentence_start_tp;
static std::chrono::steady_clock::time_point g_first_audio_in_tts_tp;
static std::chrono::steady_clock::time_point g_last_audio_rx_tp;
static bool g_tts_start_tp_valid = false;
static bool g_sentence_start_tp_valid = false;
static bool g_first_audio_in_tts_tp_valid = false;
static bool g_last_audio_rx_tp_valid = false;
static int g_downlink_audio_packet_count = 0;

// V12：适配服务端“动作流式下发”。
// 不再要求某个 seg_index 的动作段完整到齐才开始播放；只要该句动作第 0 帧/前几帧已经到达，
// 就可以按音频时间轴启动动作。播放过程中每一帧到点前再等待对应帧到达；
// 如果帧晚到，会短暂等待；仍等不到就跳过/保持上一帧，避免拖慢音频。
// 这样既兼容旧版分块 commands，也兼容新版一帧一帧流式 servo。
static const int kDownlinkOpusPacketMs = 60;
static const int kFirstSentenceTriggerWaitMaxMs = 5000;
static const int kDynamicActionReadyMaxWaitMs = 12000;
// 流式动作启动只等首帧/可播放，而不是等整段 complete。
static const int kStreamingFrameWaitMaxMs = 40;
// n_frames 是 running total。播放已经追到当前已知尾部时，如果长时间没有新 chunk，才认为本段自然结束。
static const int kStreamingSegmentIdleEndMs = 900;
// 音频不能因为没有 servo 被阻塞；动作线程最多等首帧一小会，等不到就放弃本段。
static const int kInitialServoPlayableWaitMaxMs = 700;

struct DownlinkAudioPacket {
    int packet_index;
    std::vector<char> data;
    std::chrono::steady_clock::time_point rx_tp;

    DownlinkAudioPacket() : packet_index(0) {}
};

struct SentenceAudioTrigger {
    int seg_index;
    int audio_packet_index;
    std::chrono::steady_clock::time_point sentence_start_tp;
    std::chrono::steady_clock::time_point first_audio_rx_tp;
    bool enqueued;

    SentenceAudioTrigger()
        : seg_index(-1), audio_packet_index(0), enqueued(false) {}
};

static std::mutex g_stream_audio_mutex;
static std::vector<DownlinkAudioPacket> g_stream_audio_packets;
static std::vector<SentenceAudioTrigger> g_stream_sentence_triggers;
static bool g_stream_worker_running = false;
static bool g_stream_stop_seen = false;
static bool g_stream_first_audio_valid = false;
static std::chrono::steady_clock::time_point g_stream_first_audio_rx_tp;
static int g_stream_generation = 0;

static double clamp_double(double v, double min_v, double max_v)
{
    if (v < min_v) return min_v;
    if (v > max_v) return max_v;
    return v;
}

static int clamp_int(int v, int min_v, int max_v)
{
    if (v < min_v) return min_v;
    if (v > max_v) return max_v;
    return v;
}

struct FaceSetDPointMap {
    const double* points;
    const int* pwms;
    size_t count;
    int home_pwm;
};

static bool get_facesetD_point_map(unsigned char sid, FaceSetDPointMap& out)
{
    static const double p15[] = {0.33, 0.67, 0.90};
    static const int    w15[] = {1110, 1171, 1212};
    static const double p16[] = {0.33};
    static const int    w16[] = {1640};
    static const double p17[] = {0.0, 0.35, 0.69};
    static const int    w17[] = {1985, 2048, 2109};
    static const double p18[] = {0.33};
    static const int    w18[] = {1430};
    static const double p19[] = {0.0, 0.272};
    static const int    w19[] = {1001, 1050};
    static const double p20[] = {0.0, 0.272};
    static const int    w20[] = {1891, 1940};
    static const double p21[] = {0.3, 0.6, 0.94, 1.2};
    static const int    w21[] = {1354, 1408, 1469, 1516};
    static const double p22[] = {-0.256, 0.004, 0.344, 0.644};
    static const int    w22[] = {1498, 1545, 1606, 1660};
    static const double p23[] = {-1.0, -0.5, 0.0, 0.23};
    static const int    w23[] = {1416, 1506, 1596, 1637};
    static const double p24[] = {-0.6, -0.3, 0.0, 0.3, 0.6, 0.9};
    static const int    w24[] = {1761, 1815, 1869, 1923, 1977, 2031};
    static const double p25[] = {0.237, 0.467, 0.967, 1.467};
    static const int    w25[] = {1392, 1433, 1523, 1613};
    static const double p26[] = {0.1, 0.4, 0.7, 1.0, 1.3, 1.6};
    static const int    w26[] = {1058, 1112, 1166, 1220, 1274, 1328};
    static const double p27[] = {0.0, 0.2, 0.4, 0.6, 0.8, 1.0};
    static const int    w27[] = {1505, 1541, 1577, 1613, 1649, 1685};

#define SET_MAP(P, W, HOME) do { out.points = P; out.pwms = W; out.count = sizeof(P) / sizeof((P)[0]); out.home_pwm = HOME; return true; } while (0)
    switch (sid) {
        case 15: SET_MAP(p15, w15, 1085);
        case 16: SET_MAP(p16, w16, 1640);
        case 17: SET_MAP(p17, w17, 2041);
        case 18: SET_MAP(p18, w18, 1430);
        case 19: SET_MAP(p19, w19, 1025);
        case 20: SET_MAP(p20, w20, 1915);
        case 21: SET_MAP(p21, w21, 1385);
        case 22: SET_MAP(p22, w22, 1629);
        case 23: SET_MAP(p23, w23, 1638);
        case 24: SET_MAP(p24, w24, 1959);
        case 25: SET_MAP(p25, w25, 1391);
        case 26: SET_MAP(p26, w26, 1130);
        case 27: SET_MAP(p27, w27, 1567);
        default: return false;
    }
#undef SET_MAP
}

static int normalized_to_pwm(double value, const LipServoConfig& cfg)
{
    FaceSetDPointMap map;
    if (!get_facesetD_point_map(cfg.id, map) || map.count == 0) {
        return cfg.home_pwm;
    }

    if (std::isnan(value) || std::isinf(value)) {
        return map.home_pwm;
    }

    if (map.count == 1) {
        return map.pwms[0];
    }

    if (value <= map.points[0]) {
        return map.pwms[0];
    }

    if (value >= map.points[map.count - 1]) {
        return map.pwms[map.count - 1];
    }

    for (size_t i = 0; i + 1 < map.count; ++i) {
        if (value >= map.points[i] && value <= map.points[i + 1]) {
            double ratio = (value - map.points[i]) / (map.points[i + 1] - map.points[i]);
            double pwm = map.pwms[i] + ratio * (map.pwms[i + 1] - map.pwms[i]);
            return clamp_int((int)std::lround(pwm), 0, 4000);
        }
    }

    return map.home_pwm;
}

static void release_lip_owner(unsigned short move_time_ms)
{
    robot_behavior_release_lip(move_time_ms);
}

static void try_release_lip_after_tts_complete(const char* reason)
{
    bool audio_finished = false;
    bool pending_audio_trigger = false;
    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        audio_finished = g_stream_stop_seen && !g_stream_worker_running;
        for (size_t i = 0; i < g_stream_sentence_triggers.size(); ++i) {
            if (!g_stream_sentence_triggers[i].enqueued) {
                pending_audio_trigger = true;
                break;
            }
        }
    }
    if (!audio_finished || pending_audio_trigger) {
        return;
    }

    bool actions_finished = false;
    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        if (g_tts_stop_seen && !g_servo_queue_worker_running &&
            g_pending_servo_seg_queue.empty() && g_active_seg_index < 0 &&
            !g_realtime_wait_first_audio_for_sentence &&
            g_realtime_pending_seg_index < 0) {
            g_tts_stop_seen = false;
            actions_finished = true;
        }
    }
    if (!actions_finished) {
        return;
    }

    std::ostringstream oss;
    oss << "reason=" << reason
        << ", tts_stop=1, audio_finished=1, action_queue_empty=1, handoff_ms=120";
    lip_log_event("ACTION_HOME", oss.str());
    release_lip_owner(120);
}

static bool send_one_servo_frame_from_values(const std::vector<double>& values, int move_time_ms)
{
    std::vector<std::pair<unsigned char, unsigned short> > servos;
    servos.reserve(g_lip_servo_map.size());

    for (size_t i = 0; i < g_lip_servo_map.size(); ++i) {
        const LipServoConfig& cfg = g_lip_servo_map[i];
        if (cfg.index < 0 || cfg.index >= (int)values.size()) {
            continue;
        }

        int pwm = normalized_to_pwm(values[cfg.index], cfg);
        servos.push_back(std::make_pair(cfg.id, (unsigned short)pwm));
    }

    if (servos.empty()) {
        std::cerr << "lip pose contains no valid servo channels" << std::endl;
        return false;
    }
    robot_behavior_submit_lip_pose(servos, move_time_ms);
    return true;
}

static int calc_interval_ms(int frame_ms)
{
    int interval = (int)std::lround(frame_ms * kServoPlaybackSpeedScale);
    return clamp_int(interval, 20, 1000);
}

static int calc_move_time_ms(int interval_ms)
{
    int move_time = (int)std::lround(interval_ms * kServoMoveTimeScale);
    return clamp_int(move_time, 50, 300);
}

static void cleanup_old_servo_segments_locked(int keep_from_seg)
{
    for (std::map<int, ServoSegment>::iterator it = g_servo_segments.begin(); it != g_servo_segments.end(); ) {
        if (it->first < keep_from_seg) {
            it = g_servo_segments.erase(it);
        } else {
            ++it;
        }
    }
}

static bool is_seg_in_queue_locked(int seg_index)
{
    for (std::deque<int>::const_iterator it = g_pending_servo_seg_queue.begin();
         it != g_pending_servo_seg_queue.end(); ++it) {
        if (*it == seg_index) {
            return true;
        }
    }
    return false;
}

static bool wait_until_servo_segment_playable(int seg_index, int timeout_ms, int play_token)
{
    // V13：音频不再等待 servo；这是动作线程自己的等待。
    // 只等第 0 帧可播放，等不到就放弃这个动作段，不能拖住后续语音。
    int waited = 0;
    while (waited <= timeout_ms) {
        if (g_servo_play_token.load() != play_token) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
            std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
            if (it != g_servo_segments.end() &&
                !it->second.received.empty() && it->second.received[0]) {
                return true;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waited += 10;
    }

    return false;
}

static void play_servo_segment_blocking(int seg_index, int play_token)
{
    std::ostringstream oss0;
    oss0 << "seg_index=" << seg_index
         << ", start_delay_ms=" << kLipSyncStartDelayMs
         << ", speed_scale=" << kServoPlaybackSpeedScale
         << ", move_scale=" << kServoMoveTimeScale
         << ", play_token=" << play_token
         << ", streaming_partial=1";
    lip_log_event("ACTION_SEG_PREPARE", oss0.str());

    std::chrono::steady_clock::time_point wait_begin_tp = std::chrono::steady_clock::now();
    if (!wait_until_servo_segment_playable(seg_index, kInitialServoPlayableWaitMaxMs, play_token)) {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", wait_ms=" << lip_delta_ms(wait_begin_tp, std::chrono::steady_clock::now())
            << ", result=skip_no_playable_servo_frame0";
        lip_log_event("ACTION_SEG_MISSING", oss.str());
        return;
    }

    if (g_servo_play_token.load() != play_token) {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", play_token=" << play_token
            << ", current_token=" << g_servo_play_token.load()
            << ", result=preempted_before_start";
        lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
        return;
    }

    if (kLipSyncStartDelayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kLipSyncStartDelayMs));
    }

    if (g_servo_play_token.load() != play_token) {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", play_token=" << play_token
            << ", current_token=" << g_servo_play_token.load()
            << ", result=preempted_after_delay";
        lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
        return;
    }

    int initial_n_frames = 0;
    bool initial_known = false;
    bool initial_final = false;
    int base_frame_ms = 100;
    int received_count = 0;

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
        if (it == g_servo_segments.end()) {
            std::ostringstream oss;
            oss << "seg_index=" << seg_index << ", result=skip_segment_disappeared";
            lip_log_event("ACTION_SEG_MISSING", oss.str());
            return;
        }
        initial_n_frames = it->second.n_frames;
        initial_known = it->second.n_frames_known;
        initial_final = it->second.final_received;
        base_frame_ms = it->second.frame_ms;
        for (size_t i = 0; i < it->second.received.size(); ++i) {
            if (it->second.received[i]) received_count++;
        }
        g_active_seg_index = seg_index;
    }

    int interval_ms = calc_interval_ms(base_frame_ms);
    int move_time_ms = calc_move_time_ms(interval_ms);

    std::chrono::steady_clock::time_point t_start = std::chrono::steady_clock::now();
    {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", action_start_t=" << lip_time_ms(t_start)
            << ", frames_now=" << initial_n_frames
            << ", received=" << received_count << "/" << initial_n_frames
            << ", n_frames_known=" << (initial_known ? 1 : 0)
            << ", final_received=" << (initial_final ? 1 : 0)
            << ", base_frame_ms=" << base_frame_ms
            << ", interval_ms=" << interval_ms
            << ", move_time_ms=" << move_time_ms
            << ", play_token=" << play_token
            << ", streaming_partial=1";
        if (g_first_audio_in_tts_tp_valid) {
            oss << ", since_first_audio_ms=" << lip_delta_ms(g_first_audio_in_tts_tp, t_start);
        }
        if (g_sentence_start_tp_valid) {
            oss << ", since_sentence_start_ms=" << lip_delta_ms(g_sentence_start_tp, t_start);
        }
        lip_log_event("ACTION_SEG_START", oss.str());
    }

    std::chrono::steady_clock::time_point last_reach_est_tp = t_start;
    int last_sent_frame_index = -1;

    for (int frame_index = 0; ; ++frame_index) {
        if (g_servo_play_token.load() != play_token) {
            std::ostringstream oss;
            oss << "seg_index=" << seg_index
                << ", frame=" << frame_index
                << ", play_token=" << play_token
                << ", current_token=" << g_servo_play_token.load()
                << ", result=preempted_before_frame";
            lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
            return;
        }

        int current_total = 0;
        bool current_known = false;
        {
            std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
            std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
            if (it == g_servo_segments.end()) {
                std::ostringstream oss;
                oss << "seg_index=" << seg_index
                    << ", frame=" << frame_index
                    << ", result=segment_erased";
                lip_log_event("ACTION_FRAME_ABORT", oss.str());
                return;
            }
            current_total = it->second.n_frames;
            current_known = it->second.final_received;
        }

        if (current_known && frame_index >= current_total) {
            break;
        }

        std::chrono::steady_clock::time_point t_target =
            t_start + std::chrono::milliseconds((long long)frame_index * interval_ms);
        std::this_thread::sleep_until(t_target);

        if (g_servo_play_token.load() != play_token) {
            std::ostringstream oss;
            oss << "seg_index=" << seg_index
                << ", frame=" << frame_index
                << ", play_token=" << play_token
                << ", current_token=" << g_servo_play_token.load()
                << ", result=preempted_after_wait_until";
            lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
            return;
        }

        std::vector<double> frame;
        int wait_ms = 0;
        int total_for_log = current_total;

        while (true) {
            if (g_servo_play_token.load() != play_token) {
                std::ostringstream oss;
                oss << "seg_index=" << seg_index
                    << ", frame=" << frame_index
                    << ", play_token=" << play_token
                    << ", current_token=" << g_servo_play_token.load()
                    << ", result=preempted_waiting_frame";
                lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
                return;
            }

            bool known_now = false;
            bool final_now = false;
            {
                std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
                std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
                if (it == g_servo_segments.end()) {
                    std::ostringstream oss;
                    oss << "seg_index=" << seg_index
                        << ", frame=" << frame_index
                        << ", result=segment_erased";
                    lip_log_event("ACTION_FRAME_ABORT", oss.str());
                    return;
                }

                ServoSegment& seg = it->second;
                total_for_log = seg.n_frames;
                known_now = seg.final_received;
                final_now = seg.final_received;

                if (frame_index >= 0 && frame_index < (int)seg.received.size() && seg.received[frame_index]) {
                    frame = seg.frames[frame_index];
                    break;
                }

                if ((known_now || final_now) && frame_index >= seg.n_frames) {
                    // 流式段已声明结束，没有更多帧。
                    break;
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            wait_ms += 5;

            if (wait_ms >= kStreamingFrameWaitMaxMs) {
                std::ostringstream oss;
                oss << "seg_index=" << seg_index
                    << ", frame=" << frame_index
                    << ", wait_ms=" << wait_ms
                    << ", result=skip_frame_timeout_streaming";
                lip_log_event("ACTION_FRAME_TIMEOUT", oss.str());
                break;
            }
        }

        if (frame.empty()) {
            // 若是开放流式段还没到 final，跳过本帧后继续追音频时间轴；不能因为缺帧拖慢音频。
            bool should_end = false;
            {
                std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
                std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
                if (it != g_servo_segments.end()) {
                    bool reached_running_tail = (frame_index >= it->second.n_frames);
                    bool explicit_final_end = it->second.final_received && reached_running_tail;
                    bool idle_end = false;
                    if (!it->second.final_received && reached_running_tail && it->second.last_rx_tp_valid) {
                        idle_end = lip_delta_ms(it->second.last_rx_tp, std::chrono::steady_clock::now()) >= kStreamingSegmentIdleEndMs;
                    }
                    should_end = explicit_final_end || idle_end;
                } else {
                    should_end = true;
                }
            }
            if (should_end) {
                break;
            }
            continue;
        }

        if (g_servo_play_token.load() != play_token) {
            std::ostringstream oss;
            oss << "seg_index=" << seg_index
                << ", frame=" << frame_index
                << ", play_token=" << play_token
                << ", current_token=" << g_servo_play_token.load()
                << ", result=preempted_before_send";
            lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
            return;
        }

        std::chrono::steady_clock::time_point send_begin_tp = std::chrono::steady_clock::now();
        bool ok = send_one_servo_frame_from_values(frame, move_time_ms);
        std::chrono::steady_clock::time_point send_done_tp = std::chrono::steady_clock::now();
        last_reach_est_tp = send_done_tp + std::chrono::milliseconds(move_time_ms);
        last_sent_frame_index = frame_index;

        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", frame=" << frame_index << "/" << ((total_for_log > 0) ? (total_for_log - 1) : -1)
            << ", scheduled_t=" << lip_time_ms(t_target)
            << ", send_begin_t=" << lip_time_ms(send_begin_tp)
            << ", send_done_t=" << lip_time_ms(send_done_tp)
            << ", send_ok=" << (ok ? 1 : 0)
            << ", tx_cost_ms=" << lip_delta_ms(send_begin_tp, send_done_tp)
            << ", interval_ms=" << interval_ms
            << ", move_time_ms=" << move_time_ms
            << ", reach_est_t=" << lip_time_ms(last_reach_est_tp)
            << ", reach_feedback=none"
            << ", streaming_partial=1";
        lip_log_event("ACTION_FRAME", oss.str());
    }

    if (g_servo_play_token.load() != play_token) {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", play_token=" << play_token
            << ", current_token=" << g_servo_play_token.load()
            << ", result=preempted_before_last_reach_wait";
        lip_log_event("ACTION_SEG_PREEMPTED", oss.str());
        return;
    }

    if (last_sent_frame_index >= 0) {
        std::this_thread::sleep_until(last_reach_est_tp);
    }
    std::chrono::steady_clock::time_point t_end = std::chrono::steady_clock::now();

    {
        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", action_end_t=" << lip_time_ms(t_end)
            << ", duration_ms=" << lip_delta_ms(t_start, t_end)
            << ", last_sent_frame=" << last_sent_frame_index
            << ", reached_estimated=1"
            << ", reach_feedback=none"
            << ", streaming_partial=1";
        lip_log_event("ACTION_SEG_END", oss.str());
    }

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        if (g_active_seg_index == seg_index) {
            g_active_seg_index = -1;
        }
        cleanup_old_servo_segments_locked(seg_index - 1);
    }
}

static void servo_sentence_queue_worker()
{
    while (true) {
        int seg_index = -1;
        {
            std::lock_guard<std::mutex> lock(g_servo_segments_mutex);

            if (g_pending_servo_seg_queue.empty()) {
                g_servo_queue_worker_running = false;
                g_active_seg_index = -1;

            } else {
                seg_index = g_pending_servo_seg_queue.front();
                g_pending_servo_seg_queue.pop_front();
            }
        }

        if (seg_index < 0) {
            try_release_lip_after_tts_complete("action_queue_finished");
            return;
        }

        int play_token = g_servo_play_token.load();
        play_servo_segment_blocking(seg_index, play_token);
    }
}

static void enqueue_servo_segment_by_index(int seg_index)
{
    if (seg_index < 0) {
        std::cerr << "sentence_start missing valid seg_index, ignore servo enqueue" << std::endl;
        return;
    }

    bool need_start_worker = false;
    int new_token = 0;
    int old_active = -1;
    size_t dropped_queue_count = 0;

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);

        old_active = g_active_seg_index;

        if (g_active_seg_index == seg_index || is_seg_in_queue_locked(seg_index)) {
            std::ostringstream oss;
            oss << "seg_index=" << seg_index
                << ", active_seg_index=" << g_active_seg_index
                << ", result=already_active_or_queued";
            lip_log_event("ACTION_ENQUEUE_SKIP", oss.str());
            return;
        }

        // 实时模式下，音频时间轴优先：
        // 新句子的音频已经播放到触发点时，动作不能继续排队等上一句完整播完。
        // 这里清掉旧队列，并递增 token 让当前动作尽快软停止，然后马上切到新 seg。
        dropped_queue_count = g_pending_servo_seg_queue.size();
        g_pending_servo_seg_queue.clear();
        g_pending_servo_seg_queue.push_back(seg_index);
        new_token = ++g_servo_play_token;

        std::ostringstream oss;
        oss << "seg_index=" << seg_index
            << ", queue_size=" << g_pending_servo_seg_queue.size()
            << ", active_before=" << old_active
            << ", dropped_queued=" << dropped_queue_count
            << ", new_play_token=" << new_token
            << ", preempt_active=" << ((old_active >= 0 && old_active != seg_index) ? 1 : 0);
        lip_log_event("ACTION_ENQUEUE_PREEMPT", oss.str());

        if (!g_servo_queue_worker_running) {
            g_servo_queue_worker_running = true;
            need_start_worker = true;
        }
    }

    if (need_start_worker) {
        std::thread(servo_sentence_queue_worker).detach();
    }
}
static bool process_servo_json(const json& msg)
{
    if (!msg.is_object()) {
        return false;
    }
    if (!msg.contains("type") || !msg["type"].is_string()) {
        return false;
    }

    std::string type = msg["type"].get<std::string>();
    if (type != "servo") {
        return false;
    }

    std::chrono::steady_clock::time_point servo_rx_tp = std::chrono::steady_clock::now();

    try {
        std::string session_id;
        if (msg.contains("session_id") && msg["session_id"].is_string()) {
            session_id = msg["session_id"].get<std::string>();
        }

        int seg_index = -1;
        int fps = 10;
        int dof = 13;
        int frame_ms = 100;
        int n_frames = 0;
        int frame_offset = 0;
        bool has_n_frames = false;
        bool final_received = false;

        if (msg.contains("seg_index") && msg["seg_index"].is_number_integer()) seg_index = msg["seg_index"].get<int>();
        if (msg.contains("fps") && msg["fps"].is_number_integer()) fps = msg["fps"].get<int>();
        if (msg.contains("dof") && msg["dof"].is_number_integer()) dof = msg["dof"].get<int>();
        if (msg.contains("frame_ms") && msg["frame_ms"].is_number_integer()) frame_ms = msg["frame_ms"].get<int>();
        else if (fps > 0) frame_ms = 1000 / fps;
        if (msg.contains("n_frames") && msg["n_frames"].is_number_integer()) {
            n_frames = msg["n_frames"].get<int>();
            has_n_frames = n_frames > 0;
        }
        if (msg.contains("frame_offset") && msg["frame_offset"].is_number_integer()) frame_offset = msg["frame_offset"].get<int>();
        else if (msg.contains("frame_index") && msg["frame_index"].is_number_integer()) frame_offset = msg["frame_index"].get<int>();
        else if (msg.contains("index") && msg["index"].is_number_integer()) frame_offset = msg["index"].get<int>();

        // 兼容常见流式结束字段：final/is_final/done/end/finished/last/is_last。
        const char* final_keys[] = {"final", "is_final", "done", "end", "finished", "last", "is_last"};
        for (size_t k = 0; k < sizeof(final_keys) / sizeof(final_keys[0]); ++k) {
            const char* key = final_keys[k];
            if (msg.contains(key)) {
                if (msg[key].is_boolean() && msg[key].get<bool>()) final_received = true;
                if (msg[key].is_number_integer() && msg[key].get<int>() != 0) final_received = true;
            }
        }

        if (seg_index < 0) {
            std::cerr << "servo json missing valid seg_index" << std::endl;
            return true;
        }

        if (frame_ms <= 0) frame_ms = 100;
        if (dof <= 0) dof = 13;

        std::vector<std::vector<double> > chunk_frames;

        // 兼容旧格式：commands: [[...], [...]]
        // 兼容流式格式：command/frame/values: [...]
        if (msg.contains("commands") && msg["commands"].is_array()) {
            const json& commands = msg["commands"];
            chunk_frames.reserve(commands.size());
            for (size_t i = 0; i < commands.size(); ++i) {
                if (!commands[i].is_array()) {
                    std::cerr << "commands[" << i << "] is not array" << std::endl;
                    continue;
                }
                std::vector<double> one_frame;
                one_frame.reserve(dof);
                int read_count = std::min(dof, (int)commands[i].size());
                for (int j = 0; j < read_count; ++j) {
                    double v = commands[i][j].get<double>();
                    one_frame.push_back(v);
                }
                while ((int)one_frame.size() < dof) one_frame.push_back(0.5);
                chunk_frames.push_back(one_frame);
            }
        } else {
            const json* one = NULL;
            if (msg.contains("command") && msg["command"].is_array()) one = &msg["command"];
            else if (msg.contains("frame") && msg["frame"].is_array()) one = &msg["frame"];
            else if (msg.contains("values") && msg["values"].is_array()) one = &msg["values"];
            else if (msg.contains("value") && msg["value"].is_array()) one = &msg["value"];

            if (one) {
                std::vector<double> one_frame;
                one_frame.reserve(dof);
                int read_count = std::min(dof, (int)one->size());
                for (int j = 0; j < read_count; ++j) {
                    double v = (*one)[j].get<double>();
                    one_frame.push_back(v);
                }
                while ((int)one_frame.size() < dof) one_frame.push_back(0.5);
                chunk_frames.push_back(one_frame);
            }
        }

        if (chunk_frames.empty()) {
            std::cerr << "servo streaming/chunk is empty" << std::endl;
            return true;
        }

        int end_index_exclusive = frame_offset + (int)chunk_frames.size();
        if (!has_n_frames) {
            n_frames = end_index_exclusive;
        }
        if (n_frames <= 0) n_frames = end_index_exclusive;

        int received_count = 0;
        bool complete = false;
        bool playable = false;
        bool first_chunk_for_segment = false;
        bool streaming_partial = !final_received;

        {
            std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
            ServoSegment& seg = g_servo_segments[seg_index];

            bool need_init = false;
            if (seg.n_frames <= 0) need_init = true;
            else if (seg.session_id != session_id) need_init = true;

            if (need_init) {
                seg = ServoSegment();
                seg.session_id = session_id;
                seg.seg_index = seg_index;
                seg.fps = fps;
                seg.dof = dof;
                seg.frame_ms = frame_ms;
                seg.n_frames = n_frames;
                seg.n_frames_known = has_n_frames;
                seg.final_received = final_received;
                seg.frames.resize(seg.n_frames);
                seg.received.resize(seg.n_frames, 0);
                first_chunk_for_segment = true;
            } else {
                seg.fps = fps;
                seg.dof = dof;
                seg.frame_ms = frame_ms;
                if (has_n_frames) {
                    seg.n_frames_known = true;
                    if (n_frames > seg.n_frames) {
                        seg.frames.resize(n_frames);
                        seg.received.resize(n_frames, 0);
                        seg.n_frames = n_frames;
                    } else if (n_frames < seg.n_frames && final_received) {
                        seg.n_frames = n_frames;
                        seg.frames.resize(n_frames);
                        seg.received.resize(n_frames, 0);
                    }
                } else if (end_index_exclusive > seg.n_frames) {
                    seg.frames.resize(end_index_exclusive);
                    seg.received.resize(end_index_exclusive, 0);
                    seg.n_frames = end_index_exclusive;
                }
                if (final_received) {
                    seg.final_received = true;
                    seg.n_frames_known = true;
                    if (end_index_exclusive > seg.n_frames) {
                        seg.frames.resize(end_index_exclusive);
                        seg.received.resize(end_index_exclusive, 0);
                        seg.n_frames = end_index_exclusive;
                    }
                }
            }


            seg.last_rx_tp = servo_rx_tp;
            seg.last_rx_tp_valid = true;

            for (size_t i = 0; i < chunk_frames.size(); ++i) {
                int dst_index = frame_offset + (int)i;
                if (dst_index < 0) continue;
                if (dst_index >= seg.n_frames) {
                    seg.frames.resize(dst_index + 1);
                    seg.received.resize(dst_index + 1, 0);
                    seg.n_frames = dst_index + 1;
                }
                seg.frames[dst_index] = chunk_frames[i];
                seg.received[dst_index] = 1;
            }

            if (final_received) {
                seg.final_received = true;
                seg.n_frames_known = true;
            }

            for (size_t i = 0; i < seg.received.size(); ++i) {
                if (seg.received[i]) received_count++;
            }
            playable = (!seg.received.empty() && seg.received[0] != 0);
            complete = (seg.final_received && seg.n_frames > 0 && received_count >= seg.n_frames);
            n_frames = seg.n_frames;
            has_n_frames = seg.n_frames_known;
            final_received = seg.final_received;
        }

        std::ostringstream oss;
        oss << "action_rx_t=" << lip_time_ms(servo_rx_tp)
            << ", session_id=" << session_id
            << ", seg_index=" << seg_index
            << ", fps=" << fps
            << ", dof=" << dof
            << ", frame_ms=" << frame_ms
            << ", n_frames=" << n_frames
            << ", n_frames_known=" << (has_n_frames ? 1 : 0)
            << ", final_received=" << (final_received ? 1 : 0)
            << ", frame_offset=" << frame_offset
            << ", chunk_frames=" << chunk_frames.size()
            << ", received=" << received_count << "/" << n_frames
            << ", first_chunk=" << (first_chunk_for_segment ? 1 : 0)
            << ", playable=" << (playable ? 1 : 0)
            << ", complete=" << (complete ? 1 : 0)
            << ", streaming_partial=" << (streaming_partial ? 1 : 0);
        if (g_sentence_start_tp_valid) {
            oss << ", since_sentence_start_ms=" << lip_delta_ms(g_sentence_start_tp, servo_rx_tp);
        }
        if (g_first_audio_in_tts_tp_valid) {
            oss << ", since_first_audio_ms=" << lip_delta_ms(g_first_audio_in_tts_tp, servo_rx_tp);
        }
        lip_log_event("ACTION_RX_STREAM", oss.str());

        if (playable) {
            std::ostringstream oss2;
            oss2 << "seg_index=" << seg_index
                 << ", action_playable_t=" << lip_now_ms()
                 << ", received=" << received_count << "/" << n_frames
                 << ", n_frames_known=" << (has_n_frames ? 1 : 0)
                 << ", final_received=" << (final_received ? 1 : 0);
            lip_log_event("ACTION_BUFFER_PLAYABLE", oss2.str());
        }

        if (complete) {
            std::ostringstream oss2;
            oss2 << "seg_index=" << seg_index
                 << ", action_buffer_complete_t=" << lip_now_ms()
                 << ", frames=" << received_count << "/" << n_frames;
            lip_log_event("ACTION_BUFFER_COMPLETE", oss2.str());
        }

        return true;

    } catch (const std::exception& e) {
        std::cerr << "process_servo_json failed: " << e.what() << std::endl;
        return true;
    }
}


static bool stream_generation_is_current(int generation)
{
    std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
    return generation == g_stream_generation;
}

static bool stream_fetch_audio_packet(int generation, int next_vector_index, DownlinkAudioPacket& pkt,
                                      bool& stop_seen, int& cached_count)
{
    std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
    if (generation != g_stream_generation) {
        stop_seen = true;
        cached_count = 0;
        return false;
    }

    cached_count = (int)g_stream_audio_packets.size();
    stop_seen = g_stream_stop_seen;

    if (next_vector_index >= 0 && next_vector_index < (int)g_stream_audio_packets.size()) {
        pkt = g_stream_audio_packets[next_vector_index];
        return true;
    }
    return false;
}

static int stream_enqueue_sentence_triggers_for_packet(int generation,
                                                       int packet_index,
                                                       std::chrono::steady_clock::time_point trigger_tp,
                                                       const char* trigger_mode)
{
    std::vector<int> segs_to_enqueue;
    std::vector<long long> since_sentence_ms;
    std::vector<long long> since_audio_rx_ms;

    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        if (generation != g_stream_generation) {
            return 0;
        }

        for (size_t i = 0; i < g_stream_sentence_triggers.size(); ++i) {
            SentenceAudioTrigger& trigger = g_stream_sentence_triggers[i];
            if (!trigger.enqueued && trigger.audio_packet_index == packet_index) {
                trigger.enqueued = true;
                segs_to_enqueue.push_back(trigger.seg_index);
                since_sentence_ms.push_back(lip_delta_ms(trigger.sentence_start_tp, trigger_tp));
                since_audio_rx_ms.push_back(lip_delta_ms(trigger.first_audio_rx_tp, trigger_tp));
            }
        }
    }

    for (size_t i = 0; i < segs_to_enqueue.size(); ++i) {
        std::ostringstream oss;
        oss << "seg_index=" << segs_to_enqueue[i]
            << ", trigger_packet_index=" << packet_index
            << ", action_trigger_t=" << lip_time_ms(trigger_tp)
            << ", trigger_mode=" << (trigger_mode ? trigger_mode : "unknown")
            << ", action_lead_before_audio_ms=" << kActionLeadBeforeAudioMs
            << ", since_sentence_start_ms=" << since_sentence_ms[i]
            << ", rx_to_trigger_delay_ms=" << since_audio_rx_ms[i]
            << ", action_trigger=enqueue_before_audio_feed";
        lip_log_event("AUDIO_REPLAY_SENTENCE_TRIGGER", oss.str());
        enqueue_servo_segment_by_index(segs_to_enqueue[i]);
    }

    return (int)segs_to_enqueue.size();
}

static bool is_servo_segment_complete_threadsafe(int seg_index, int& received_count, int& total_frames)
{
    // V12：这里名字保留，实际语义改成“动作可播放”。
    // 流式动作不再等待整段 complete；只要第 0 帧已经到达，就允许音频回放触发动作。
    received_count = 0;
    total_frames = 0;

    std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
    std::map<int, ServoSegment>::iterator it = g_servo_segments.find(seg_index);
    if (it == g_servo_segments.end()) {
        return false;
    }

    total_frames = it->second.n_frames;
    for (size_t i = 0; i < it->second.received.size(); ++i) {
        if (it->second.received[i]) received_count++;
    }

    if (total_frames <= 0 || it->second.received.empty()) {
        return false;
    }

    return it->second.received[0] != 0;
}

static std::string join_int_vector(const std::vector<int>& values)
{
    std::ostringstream oss;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) oss << ",";
        oss << values[i];
    }
    return oss.str();
}

static bool stream_wait_first_sentence_trigger_available(int generation)
{
    std::chrono::steady_clock::time_point wait_begin_tp = std::chrono::steady_clock::now();
    bool logged_start = false;

    while (true) {
        bool has_trigger = false;
        bool stop_seen = false;
        int cached_audio_packets = 0;

        {
            std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
            if (generation != g_stream_generation) {
                return false;
            }
            has_trigger = !g_stream_sentence_triggers.empty();
            stop_seen = g_stream_stop_seen;
            cached_audio_packets = (int)g_stream_audio_packets.size();
        }

        if (has_trigger) {
            std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();
            if (logged_start) {
                std::ostringstream oss;
                oss << "generation=" << generation
                    << ", wait_done_t=" << lip_time_ms(now_tp)
                    << ", wait_ms=" << lip_delta_ms(wait_begin_tp, now_tp)
                    << ", cached_audio_packets=" << cached_audio_packets
                    << ", result=first_sentence_trigger_ready";
                lip_log_event("AUDIO_WAIT_FIRST_TRIGGER_READY", oss.str());
            }
            return true;
        }

        if (stop_seen) {
            std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();
            std::ostringstream oss;
            oss << "generation=" << generation
                << ", wait_ms=" << lip_delta_ms(wait_begin_tp, now_tp)
                << ", cached_audio_packets=" << cached_audio_packets
                << ", result=stop_seen_without_sentence_trigger";
            lip_log_event("AUDIO_WAIT_FIRST_TRIGGER_END", oss.str());
            return false;
        }

        std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();
        long long waited_ms = lip_delta_ms(wait_begin_tp, now_tp);
        if (waited_ms >= kFirstSentenceTriggerWaitMaxMs) {
            std::ostringstream oss;
            oss << "generation=" << generation
                << ", wait_ms=" << waited_ms
                << ", cached_audio_packets=" << cached_audio_packets
                << ", result=timeout_no_sentence_trigger";
            lip_log_event("AUDIO_WAIT_FIRST_TRIGGER_TIMEOUT", oss.str());
            return false;
        }

        if (!logged_start) {
            std::ostringstream oss;
            oss << "generation=" << generation
                << ", wait_begin_t=" << lip_time_ms(wait_begin_tp)
                << ", max_wait_ms=" << kFirstSentenceTriggerWaitMaxMs
                << ", reason=first_audio_cached_but_sentence_trigger_not_ready";
            lip_log_event("AUDIO_WAIT_FIRST_TRIGGER_START", oss.str());
            logged_start = true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

static std::vector<int> stream_get_pending_trigger_segs_for_packet(int generation, int packet_index)
{
    std::vector<int> segs;

    std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
    if (generation != g_stream_generation) {
        return segs;
    }

    for (size_t i = 0; i < g_stream_sentence_triggers.size(); ++i) {
        const SentenceAudioTrigger& trigger = g_stream_sentence_triggers[i];
        if (!trigger.enqueued && trigger.audio_packet_index == packet_index) {
            segs.push_back(trigger.seg_index);
        }
    }

    return segs;
}

static bool stream_wait_actions_ready_for_packet(int generation, int packet_index)
{
    // V13：根据服务端协议，servo 是旁路 best-effort 流，可能没有、可能迟到、n_frames 也是 running total。
    // 因此音频回放不能等待 servo 完整，也不再等待第 0 帧。
    // 如果这个音频包正好是某句第一包，只记录当前 servo 缓存状态；真正的动作线程会自己等待第 0 帧一小会，
    // 等不到就放弃动作段，不影响音频继续播放。
    std::vector<int> segs = stream_get_pending_trigger_segs_for_packet(generation, packet_index);
    if (segs.empty()) {
        return true;
    }

    std::ostringstream status;
    for (size_t i = 0; i < segs.size(); ++i) {
        int received = 0;
        int total = 0;
        bool playable = is_servo_segment_complete_threadsafe(segs[i], received, total);
        if (i) status << ";";
        status << "seg" << segs[i] << "=" << received << "/" << total
               << ",playable0=" << (playable ? 1 : 0);
    }

    std::ostringstream oss;
    oss << "generation=" << generation
        << ", packet_index=" << packet_index
        << ", segs=" << join_int_vector(segs)
        << ", status=" << status.str()
        << ", result=best_effort_no_audio_wait";
    lip_log_event("ACTION_WAIT_PLAYABLE_SKIP", oss.str());
    return true;
}


static void stream_audio_worker(int generation)
{
    std::chrono::steady_clock::time_point first_rx_tp;
    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        if (generation != g_stream_generation || !g_stream_first_audio_valid) {
            g_stream_worker_running = false;
            return;
        }
        first_rx_tp = g_stream_first_audio_rx_tp;
    }

    {
        std::ostringstream oss;
        oss << "generation=" << generation
            << ", first_audio_rx_t=" << lip_time_ms(first_rx_tp)
            << ", mode=best_effort_streaming_servo_running_nframes"
            << ", fixed_buffer_ms=0"
            << ", packet_interval_ms=" << kDownlinkOpusPacketMs;
        lip_log_event("AUDIO_DYNAMIC_BUFFER_START", oss.str());
    }

    int next_vector_index = 0;
    bool replay_started = false;
    std::chrono::steady_clock::time_point replay_start_tp = std::chrono::steady_clock::now();

    while (true) {
        DownlinkAudioPacket pkt;
        bool stop_seen = false;
        int cached_count = 0;
        bool has_packet = stream_fetch_audio_packet(generation, next_vector_index, pkt, stop_seen, cached_count);

        if (!has_packet) {
            if (stop_seen) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        if (next_vector_index == 0) {
            // 第一包音频先暂存；等 sentence_start 对应的动作触发关系出现。
            // 如果 sentence_start 已经来过，这里会立即返回。
            stream_wait_first_sentence_trigger_available(generation);
        }

        std::chrono::steady_clock::time_point target_tp;
        if (!replay_started) {
            target_tp = std::chrono::steady_clock::now();
        } else {
            target_tp = replay_start_tp + std::chrono::milliseconds((long long)next_vector_index * kDownlinkOpusPacketMs);
            std::this_thread::sleep_until(target_tp);
        }

        // V13：如果当前音频包是某句语音的第一包，只检查/记录对应动作是否已经可播放，不阻塞音频。
        stream_wait_actions_ready_for_packet(generation, pkt.packet_index);

        std::chrono::steady_clock::time_point after_ready_tp = std::chrono::steady_clock::now();
        if (!replay_started) {
            replay_started = true;
            replay_start_tp = after_ready_tp;
            target_tp = replay_start_tp;

            std::ostringstream oss;
            oss << "generation=" << generation
                << ", replay_start_t=" << lip_time_ms(replay_start_tp)
                << ", first_audio_rx_t=" << lip_time_ms(first_rx_tp)
                << ", dynamic_wait_ms=" << lip_delta_ms(first_rx_tp, replay_start_tp)
                << ", reason=first_audio_replay_no_servo_block";
            lip_log_event("AUDIO_REPLAY_START", oss.str());
        } else if (after_ready_tp > target_tp) {
            long long pause_ms = lip_delta_ms(target_tp, after_ready_tp);
            if (pause_ms > 0) {
                replay_start_tp += std::chrono::milliseconds(pause_ms);
                target_tp = after_ready_tp;

                std::ostringstream oss;
                oss << "generation=" << generation
                    << ", packet_index=" << pkt.packet_index
                    << ", pause_ms=" << pause_ms
                    << ", schedule_shifted=1"
                    << ", reason=non_blocking_servo_check";
                lip_log_event("AUDIO_REPLAY_SCHEDULE_SHIFT", oss.str());
            }
        }

        // V10：如果当前包是某句语音的第一包，先启动动作，再延迟一点点喂音频。
        // 这样可以修正“音频结束后动作还在执行”的轻微滞后。
        int pre_enqueued = stream_enqueue_sentence_triggers_for_packet(
            generation, pkt.packet_index, std::chrono::steady_clock::now(), "pre_audio_feed");
        if (pre_enqueued > 0 && kActionLeadBeforeAudioMs > 0) {
            std::ostringstream lead_oss;
            lead_oss << "packet_index=" << pkt.packet_index
                     << ", pre_enqueued=" << pre_enqueued
                     << ", sleep_before_audio_ms=" << kActionLeadBeforeAudioMs;
            lip_log_event("ACTION_LEAD_BEFORE_AUDIO", lead_oss.str());
            std::this_thread::sleep_for(std::chrono::milliseconds(kActionLeadBeforeAudioMs));
            target_tp = std::chrono::steady_clock::now();
        }

        std::chrono::steady_clock::time_point feed_begin_tp = std::chrono::steady_clock::now();
        if (g_ipc_ep_audio) {
            g_ipc_ep_audio->send(g_ipc_ep_audio, pkt.data.data(), pkt.data.size());
        } else {
            std::cerr << "CTRL: g_ipc_ep_audio is NULL!" << std::endl;
        }
        std::chrono::steady_clock::time_point feed_done_tp = std::chrono::steady_clock::now();

        if (next_vector_index == 0 || pre_enqueued > 0 || (pkt.packet_index % 50) == 0) {
            std::ostringstream oss;
            oss << "packet_index=" << pkt.packet_index
                << ", packet_size=" << pkt.data.size()
                << ", scheduled_t=" << lip_time_ms(target_tp)
                << ", feed_begin_t=" << lip_time_ms(feed_begin_tp)
                << ", feed_done_t=" << lip_time_ms(feed_done_tp)
                << ", feed_cost_ms=" << lip_delta_ms(feed_begin_tp, feed_done_tp)
                << ", rx_to_replay_ms=" << lip_delta_ms(pkt.rx_tp, feed_begin_tp)
                << ", cached_count=" << cached_count;
            lip_log_event(next_vector_index == 0 ? "AUDIO_REPLAY_FIRST_PACKET" : "AUDIO_REPLAY_PACKET", oss.str());
        }

        // 对应句子的动作已经在喂音频前触发；这里不再重复触发。
        next_vector_index++;
    }

    std::chrono::steady_clock::time_point end_tp = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        if (generation == g_stream_generation) {
            g_stream_worker_running = false;
        }
    }

    std::ostringstream oss;
    oss << "generation=" << generation
        << ", replay_end_t=" << lip_time_ms(end_tp)
        << ", packets_replayed=" << next_vector_index;
    lip_log_event("AUDIO_REPLAY_END", oss.str());

    try_release_lip_after_tts_complete("audio_replay_finished");
}

static void lip_sync_cache_downlink_audio_packet(const char *buffer, size_t size,
                                                 std::chrono::steady_clock::time_point audio_rx_tp)
{
    int packet_index = 0;
    bool first_audio_in_tts = false;
    bool need_start_worker = false;
    int worker_generation = 0;
    int trigger_seg = -1;
    std::chrono::steady_clock::time_point sentence_start_tp_local;
    bool sentence_start_valid_local = false;
    std::chrono::steady_clock::time_point tts_start_tp_local;
    bool tts_start_valid_local = false;

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        if (g_realtime_tts_active) {
            g_downlink_audio_packet_count++;
            packet_index = g_downlink_audio_packet_count;
            g_last_audio_rx_tp = audio_rx_tp;
            g_last_audio_rx_tp_valid = true;

            if (!g_first_audio_in_tts_tp_valid) {
                g_first_audio_in_tts_tp = audio_rx_tp;
                g_first_audio_in_tts_tp_valid = true;
                first_audio_in_tts = true;
            }
        }

        if (g_tts_start_tp_valid) {
            tts_start_tp_local = g_tts_start_tp;
            tts_start_valid_local = true;
        }
        if (g_sentence_start_tp_valid) {
            sentence_start_tp_local = g_sentence_start_tp;
            sentence_start_valid_local = true;
        }

        if (g_realtime_tts_active && g_realtime_wait_first_audio_for_sentence &&
            g_realtime_pending_seg_index >= 0) {
            trigger_seg = g_realtime_pending_seg_index;
            g_realtime_pending_seg_index = -1;
            g_realtime_wait_first_audio_for_sentence = false;
        }
    }

    if (packet_index <= 0) {
        // 理论上不应该发生；为了不丢音频，非 TTS 活跃期仍然直通。
        if (g_ipc_ep_audio) {
            g_ipc_ep_audio->send(g_ipc_ep_audio, buffer, size);
        }
        return;
    }

    DownlinkAudioPacket pkt;
    pkt.packet_index = packet_index;
    pkt.rx_tp = audio_rx_tp;
    pkt.data.assign(buffer, buffer + size);

    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        g_stream_audio_packets.push_back(pkt);
        if (!g_stream_first_audio_valid) {
            g_stream_first_audio_valid = true;
            g_stream_first_audio_rx_tp = audio_rx_tp;
        }

        if (trigger_seg >= 0) {
            SentenceAudioTrigger trigger;
            trigger.seg_index = trigger_seg;
            trigger.audio_packet_index = packet_index;
            trigger.first_audio_rx_tp = audio_rx_tp;
            trigger.sentence_start_tp = sentence_start_valid_local ? sentence_start_tp_local : audio_rx_tp;
            g_stream_sentence_triggers.push_back(trigger);
        }

        if (!g_stream_worker_running) {
            g_stream_worker_running = true;
            need_start_worker = true;
            worker_generation = g_stream_generation;
        }
    }

    if (first_audio_in_tts) {
        std::ostringstream oss;
        oss << "audio_rx_t=" << lip_time_ms(audio_rx_tp)
            << ", packet_size=" << size
            << ", packet_index=" << packet_index
            << ", mode=dynamic_buffer_no_immediate_udp";
        if (tts_start_valid_local) {
            oss << ", since_tts_start_ms=" << lip_delta_ms(tts_start_tp_local, audio_rx_tp);
        }
        lip_log_event("AUDIO_FIRST_IN_TTS", oss.str());
    }

    if (trigger_seg >= 0) {
        std::ostringstream oss;
        oss << "seg_index=" << trigger_seg
            << ", first_audio_after_sentence_rx_t=" << lip_time_ms(audio_rx_tp)
            << ", packet_size=" << size
            << ", packet_index=" << packet_index;
        if (sentence_start_valid_local) {
            oss << ", since_sentence_start_ms=" << lip_delta_ms(sentence_start_tp_local, audio_rx_tp);
        }
        if (tts_start_valid_local) {
            oss << ", since_tts_start_ms=" << lip_delta_ms(tts_start_tp_local, audio_rx_tp);
        }
        oss << ", action_trigger=dynamic_wait_until_audio_replay";
        lip_log_event("AUDIO_FIRST_FOR_SENTENCE", oss.str());
    }

    if (need_start_worker) {
        std::thread(stream_audio_worker, worker_generation).detach();
    }
}

static void lip_sync_on_audio_packet(size_t packet_size,
                                      std::chrono::steady_clock::time_point audio_rx_tp,
                                      std::chrono::steady_clock::time_point audio_feed_done_tp)
{
    // V7 关键点：音频已经被转给 sound_app 后，才触发本句动作。
    // 这里记录的是 control_center 的“收到音频/喂给 sound_app”时间，不是喇叭真实出声时间。
    int seg_to_start = -1;
    bool first_audio_in_tts = false;
    int packet_index = 0;
    std::chrono::steady_clock::time_point tts_start_tp_local;
    bool tts_start_valid_local = false;
    std::chrono::steady_clock::time_point sentence_start_tp_local;
    bool sentence_start_valid_local = false;

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);

        if (g_realtime_tts_active) {
            g_downlink_audio_packet_count++;
            packet_index = g_downlink_audio_packet_count;
            g_last_audio_rx_tp = audio_rx_tp;
            g_last_audio_rx_tp_valid = true;

            if (!g_first_audio_in_tts_tp_valid) {
                g_first_audio_in_tts_tp = audio_rx_tp;
                g_first_audio_in_tts_tp_valid = true;
                first_audio_in_tts = true;
            }
        }

        if (g_tts_start_tp_valid) {
            tts_start_tp_local = g_tts_start_tp;
            tts_start_valid_local = true;
        }
        if (g_sentence_start_tp_valid) {
            sentence_start_tp_local = g_sentence_start_tp;
            sentence_start_valid_local = true;
        }

        if (g_realtime_tts_active && g_realtime_wait_first_audio_for_sentence &&
            g_realtime_pending_seg_index >= 0) {
            seg_to_start = g_realtime_pending_seg_index;
            g_realtime_pending_seg_index = -1;
            g_realtime_wait_first_audio_for_sentence = false;
        }
    }

    if (first_audio_in_tts) {
        std::ostringstream oss;
        oss << "audio_rx_t=" << lip_time_ms(audio_rx_tp)
            << ", audio_feed_done_t=" << lip_time_ms(audio_feed_done_tp)
            << ", feed_cost_ms=" << lip_delta_ms(audio_rx_tp, audio_feed_done_tp)
            << ", packet_size=" << packet_size
            << ", packet_index=" << packet_index;
        if (tts_start_valid_local) {
            oss << ", since_tts_start_ms=" << lip_delta_ms(tts_start_tp_local, audio_rx_tp);
        }
        lip_log_event("AUDIO_FIRST_IN_TTS", oss.str());
    }

    if (seg_to_start >= 0) {
        std::ostringstream oss;
        oss << "seg_index=" << seg_to_start
            << ", first_audio_after_sentence_rx_t=" << lip_time_ms(audio_rx_tp)
            << ", audio_feed_done_t=" << lip_time_ms(audio_feed_done_tp)
            << ", packet_size=" << packet_size
            << ", packet_index=" << packet_index;
        if (sentence_start_valid_local) {
            oss << ", since_sentence_start_ms=" << lip_delta_ms(sentence_start_tp_local, audio_rx_tp);
        }
        if (tts_start_valid_local) {
            oss << ", since_tts_start_ms=" << lip_delta_ms(tts_start_tp_local, audio_rx_tp);
        }
        oss << ", action_trigger=enqueue_now";
        lip_log_event("AUDIO_FIRST_FOR_SENTENCE", oss.str());

        enqueue_servo_segment_by_index(seg_to_start);
    }
}

static void lip_sync_on_tts_start()
{
    std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        // 新一轮 TTS 开始，重置流式音频缓冲。generation 用来让上一轮 worker 自动退出。
        g_stream_generation++;
        g_stream_audio_packets.clear();
        g_stream_sentence_triggers.clear();
        g_stream_worker_running = false;
        g_stream_stop_seen = false;
        g_stream_first_audio_valid = false;
    }

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        g_realtime_tts_active = true;
        g_realtime_pending_seg_index = -1;
        g_realtime_wait_first_audio_for_sentence = false;
        g_tts_stop_seen = false;

        g_tts_start_tp = now_tp;
        g_tts_start_tp_valid = true;
        g_sentence_start_tp_valid = false;
        g_first_audio_in_tts_tp_valid = false;
        g_last_audio_rx_tp_valid = false;
        g_downlink_audio_packet_count = 0;
    }

    std::ostringstream oss;
    oss << "tts_start_rx_t=" << lip_time_ms(now_tp)
        << ", mode=dynamic_buffer_wait_action_ready"
        << ", fixed_buffer_ms=0"
        << ", audio_packet_ms=" << kDownlinkOpusPacketMs;
    lip_log_event("TTS_START_RX", oss.str());
}

static void lip_sync_on_sentence_start(int seg_index)
{
    std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();

    if (seg_index < 0) {
        std::cerr << "TTS sentence_start missing seg_index, ignore realtime servo" << std::endl;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        g_realtime_pending_seg_index = seg_index;
        g_realtime_wait_first_audio_for_sentence = true;
        g_sentence_start_tp = now_tp;
        g_sentence_start_tp_valid = true;
    }

    std::ostringstream oss;
    oss << "sentence_start_rx_t=" << lip_time_ms(now_tp)
        << ", seg_index=" << seg_index;
    if (g_tts_start_tp_valid) {
        oss << ", since_tts_start_ms=" << lip_delta_ms(g_tts_start_tp, now_tp);
    }
    oss << ", action=wait_first_audio_then_wait_action_ready";
    lip_log_event("SENTENCE_START_RX", oss.str());
}

static void lip_sync_on_tts_stop()
{
    // V9：stop 只表示服务端这一轮 TTS 下发结束。
    // 它不会截断动作，也不会立刻回 home；动态音频 worker 会继续把已缓存音频喂完，动作队列自然播完后再回 home。
    std::chrono::steady_clock::time_point now_tp = std::chrono::steady_clock::now();

    int pending_seg_to_start = -1;
    int audio_packets = 0;
    bool last_audio_valid_local = false;
    std::chrono::steady_clock::time_point last_audio_tp_local;
    bool first_audio_valid_local = false;
    std::chrono::steady_clock::time_point first_audio_tp_local;
    bool tts_start_valid_local = false;
    std::chrono::steady_clock::time_point tts_start_tp_local;
    int cached_audio_packets = 0;
    int pending_triggers = 0;
    std::vector<int> stop_fallback_segs;

    {
        std::lock_guard<std::mutex> lock(g_servo_segments_mutex);
        if (g_realtime_wait_first_audio_for_sentence && g_realtime_pending_seg_index >= 0) {
            pending_seg_to_start = g_realtime_pending_seg_index;
            g_realtime_pending_seg_index = -1;
            g_realtime_wait_first_audio_for_sentence = false;
        }

        audio_packets = g_downlink_audio_packet_count;
        if (g_last_audio_rx_tp_valid) {
            last_audio_valid_local = true;
            last_audio_tp_local = g_last_audio_rx_tp;
        }
        if (g_first_audio_in_tts_tp_valid) {
            first_audio_valid_local = true;
            first_audio_tp_local = g_first_audio_in_tts_tp;
        }
        if (g_tts_start_tp_valid) {
            tts_start_valid_local = true;
            tts_start_tp_local = g_tts_start_tp;
        }

        g_realtime_tts_active = false;
        g_tts_stop_seen = true;
    }

    {
        std::lock_guard<std::mutex> lock(g_stream_audio_mutex);
        g_stream_stop_seen = true;
        cached_audio_packets = (int)g_stream_audio_packets.size();
        for (size_t i = 0; i < g_stream_sentence_triggers.size(); ++i) {
            if (!g_stream_sentence_triggers[i].enqueued) {
                pending_triggers++;
                // tts/stop means no more audio packets will arrive. Claim all
                // remaining triggers while holding the stream lock so the
                // audio worker cannot enqueue the same segment concurrently.
                g_stream_sentence_triggers[i].enqueued = true;
                stop_fallback_segs.push_back(g_stream_sentence_triggers[i].seg_index);
            }
        }
    }

    std::ostringstream oss;
    oss << "tts_stop_rx_t=" << lip_time_ms(now_tp)
        << ", audio_packets=" << audio_packets
        << ", cached_audio_packets=" << cached_audio_packets
        << ", pending_sentence_triggers=" << pending_triggers;
    if (tts_start_valid_local) {
        oss << ", since_tts_start_ms=" << lip_delta_ms(tts_start_tp_local, now_tp);
    }
    if (first_audio_valid_local) {
        oss << ", since_first_audio_ms=" << lip_delta_ms(first_audio_tp_local, now_tp);
    }
    if (last_audio_valid_local) {
        oss << ", last_audio_rx_t=" << lip_time_ms(last_audio_tp_local)
            << ", since_last_audio_ms=" << lip_delta_ms(last_audio_tp_local, now_tp);
    }
    oss << ", stop_cuts_action=0"
        << ", action=finish_dynamic_buffered_audio_and_actions";
    lip_log_event("TTS_STOP_RX", oss.str());

    for (size_t i = 0; i < stop_fallback_segs.size(); ++i) {
        std::ostringstream fallback_log;
        fallback_log << "seg_index=" << stop_fallback_segs[i]
                     << ", reason=tts_stop_pending_audio_trigger"
                     << ", fallback=direct_enqueue";
        lip_log_event("ACTION_ENQUEUE_FALLBACK", fallback_log.str());
        enqueue_servo_segment_by_index(stop_fallback_segs[i]);
    }

    if (pending_seg_to_start >= 0) {
        // No audio arrived after sentence_start. At tts/stop every previously
        // cached packet may already have been replayed, so attaching this
        // segment to the last packet can create a trigger that can never fire.
        // Enqueue it directly; the action worker still waits briefly for frame
        // zero and the normal completion path releases lip ownership.
        std::ostringstream oss2;
        oss2 << "seg_index=" << pending_seg_to_start
             << ", reason=tts_stop_before_first_audio"
             << ", fallback=direct_enqueue";
        lip_log_event("ACTION_ENQUEUE_FALLBACK", oss2.str());
        enqueue_servo_segment_by_index(pending_seg_to_start);
    }

    try_release_lip_after_tts_complete("tts_stop_no_pending_workers");
}

// ================= LSC32 lip-sync servo control end =================

static void process_other_json(const char *buffer, size_t size)
{
    try {
        // Parse JSON data
        json j = json::parse(buffer);
        
        if (!j.contains("type"))
            return;

        // 服务端下发口型/舵机控制块：{"type":"servo", ...}
        // 这里处理完直接返回，避免进入 tts/stt/llm 分支。
        if (j["type"] == "mcp") {
            if (j.contains("payload")) {
                mcp_handle_payload(j["payload"]);
            }
            return;
        }

        if (j["type"] == "blink") {
            robot_behavior_handle_blink_json(j);
            return;
        }

        if (j["type"] == "expression") {
            robot_behavior_handle_expression_json(j);
            return;
        }

        if (process_servo_json(j)) {
            return;
        }
        
        if (j["type"] == "tts") {
            auto state = j["state"];
            if (state == "start") {
                // 下发语音：关闭上传录音；V8 对下行音频做 2000ms 流式缓冲，动作在对应音频包回放时触发。
                cancel_delayed_listen_resume();
                lip_sync_on_tts_start();
                g_audio_upload_enable.store(0);
                set_device_state(kDeviceStateListening);
                send_device_state();
            } else if (state == "stop") {
                // 本次下发结束；音频回放和口型队列都结束后再释放嘴部所有权。
                lip_sync_on_tts_stop();
                schedule_delayed_listen_resume();
            } else if (state == "sentence_start") {
                // 取出"text", 通知GUI，同时用 seg_index 启动对应段口型动作。
                // 新版服务端会在 tts sentence_start 中带 seg_index。
                auto text = j["text"];
                send_stt(text.get<std::string>());

                int tts_seg_index = -1;
                if (j.contains("seg_index") && j["seg_index"].is_number_integer()) {
                    tts_seg_index = j["seg_index"].get<int>();
                }
                lip_sync_on_sentence_start(tts_seg_index);

                send_start_listening_req(kListeningModeAutoStop);
                set_device_state(kDeviceStateSpeaking);
                send_device_state();
            }
        } else if (j["type"] == "stt") {
            // 表示服务器端识别到了用户语音, 取出"text", 通知GUI
            auto text = j["text"];
            send_stt(text.get<std::string>());
        } else if (j["type"] == "llm") {
            // 有"happy"等取值
        /*
            "neutral",
            "happy",
            "laughing",
            "funny",
            "sad",
            "angry",
            "crying",
            "loving",
            "embarrassed",
            "surprised",
            "shocked",
            "thinking",
            "winking",
            "cool",
            "relaxed",
            "delicious",
            "kissy",
            "confident",
            "sleepy",
            "silly",
            "confused"
        */          
            auto emotion = j["emotion"];
        } else if (j["type"] == "iot") {
            
        }
    } catch (json::parse_error& e) {
        std::cout << "Failed to parse JSON message: " << e.what() << std::endl;
    } catch (std::exception& e) {
        std::cout << "Error processing message: " << e.what() << std::endl;
    }
}

static void process_txt_data_downloaded(const char *buffer, size_t size)
{
    try {
        // Parse the JSON message
        json j = json::parse(buffer);

        // Check if the message matches the expected structure
        if (j.contains("type") && j["type"] == "hello") {
            process_hello_json(buffer, size);
        } else {
            process_other_json(buffer, size);
        }
         
    } catch (json::parse_error& e) {
        std::cout << "Failed to parse JSON message: " << e.what() << std::endl;
    } catch (std::exception& e) {
        std::cout << "Error processing message: " << e.what() << std::endl;
    }
}

int process_opus_data_uploaded(char *buffer, size_t size, void *user_data)
{
#if 0    
    static int file_number = 1;
    // 构造文件名
    char filename[20];
    snprintf(filename, sizeof(filename), "test%03d.opus", file_number);

    // 打开文件
    FILE *file = fopen(filename, "wb");
    if (file) {
        // 写入Opus数据
        fwrite(buffer, 1, size, file);
        fclose(file);
        file_number++; // 增加文件编号
    } else {
        fprintf(stderr, "Failed to open file %s for writing\n", filename);
    }   
#endif
    if (g_audio_upload_enable.load()) {
        static int cnt = 0;
        cnt++;
        // 上行录音日志太多，默认关闭。需要排查上行时再打开。
        // if ((cnt % 100) == 0)
        //     std::cout << "Send opus data to server: " << size << " count: " << cnt << std::endl;
        websocket_send_binary(buffer, size);
    }
    return 0;
}

int process_ui_data(char *buffer, size_t size, void *user_data)
{
    return 0;
}

/**
 * 从配置文件中读取 UUID
 *
 * 该函数尝试从 /etc/xiaozhi.cfg 文件中读取 UUID。
 * 如果文件存在且包含有效的 UUID，则返回该 UUID。
 * 否则，返回空字符串。
 *
 * @return 从配置文件中读取的 UUID，如果未找到则返回空字符串
 */
std::string read_uuid_from_config() {
    std::ifstream config_file(CFG_FILE);
    if (!config_file.is_open()) {
        std::cerr << "Failed to open " CFG_FILE " for reading" << std::endl;
        return "";
    }

    try {
        json config_json;
        config_file >> config_json;
        config_file.close();

        if (config_json.contains("uuid")) {
            return config_json["uuid"].get<std::string>();
        }
    } catch (const nlohmann::json::parse_error& e) {
        std::cerr << "Failed to parse " CFG_FILE ": " << e.what() << std::endl;
    }

    return "";
}

/**
 * 将 UUID 写入配置文件
 *
 * 该函数将给定的 UUID 写入 /etc/xiaozhi.cfg 文件。
 * 如果文件不存在，则创建新文件。
 *
 * @param uuid 要写入配置文件的 UUID
 * @return 成功写入文件返回 true，否则返回 false
 */
bool write_uuid_to_config(const std::string& uuid) {
    std::ofstream config_file(CFG_FILE);
    if (!config_file.is_open()) {
        std::cerr << "Failed to open " CFG_FILE " for writing" << std::endl;
        return false;
    }

    try {
        json config_json;
        config_json["uuid"] = uuid;
        config_file << config_json.dump(4); // 使用 4 个空格进行缩进
        config_file.close();
        return true;
    } catch (const nlohmann::json::parse_error& e) {
        std::cerr << "Failed to write to " CFG_FILE ": " << e.what() << std::endl;
    }

    return false;
}

int main(int argc, char **argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--robot-self-test") == 0) {
        return robot_behavior_run_self_tests() ? 0 : 1;
    }
    if (!robot_behavior_start()) {
        std::cerr << "Failed to start robot behavior engine" << std::endl;
        return -1;
    }

    char active_code[20] = "";

    // 获取无线网卡的 MAC 地址
    std::string mac = get_wireless_mac_address();
    if (mac.empty()) {
        std::cerr << "Failed to get wireless MAC address" << std::endl;
        mac = "00:00:00:00:00:00"; // 默认值，可以根据需要修改
    }

    // 读取配置文件中的 UUID
    std::string uuid = read_uuid_from_config();
    if (uuid.empty()) {
        std::cerr << "UUID not found in " CFG_FILE << std::endl;
        // 生成新的 UUID
        uuid = generate_uuid();
        std::cout << "Generated new UUID: " << uuid << std::endl;

        // 将新的 UUID 写入配置文件
        if (!write_uuid_to_config(uuid)) {
            std::cerr << "Failed to write UUID to " CFG_FILE << std::endl;
        } else {
            std::cout << "UUID written to " CFG_FILE << std::endl;
        }
    } else {
        std::cout << "UUID from " CFG_FILE ": " << uuid << std::endl;
    }    

    g_ipc_ep_audio = ipc_endpoint_create_udp(AUDIO_PORT_UP, AUDIO_PORT_DOWN, process_opus_data_uploaded, NULL);
    g_ipc_ep_ui = ipc_endpoint_create_udp(UI_PORT_UP, UI_PORT_DOWN, process_ui_data, NULL);

    http_data_t http_data;
    http_data.url = "http://ota.xerobot.uk/xiaozhi/ota/";

    // 替换 http_data.post 中的 uuid
    std::ostringstream post_stream;
    post_stream << R"(
        {
            "uuid":")" << uuid << R"(",
            "application": {
                "name": "xiaozhi_linux_100ask", 
                "version": "1.0.0"
            },
            "ota": {
            },
            "board": {
                "type": "100ask_linux_board", 
                "name": "100ask_imx6ull_board" 
            }
        }
    )";
    http_data.post = post_stream.str();

    // 替换 http_data.headers 中的 Device-Id
    std::ostringstream headers_stream;
    headers_stream << R"(
        {
        "Activation-Version": "1.0.0",
        "Content-Type": "application/json",
        "Device-Id": ")" << mac << R"(",
        "Client-Id": ")" << uuid << R"(",
        "User-Agent": "weidongshan1",
        "Accept-Language": "zh-CN"
        }
    )";
    http_data.headers = headers_stream.str();

    while (0 != active_device(&http_data, active_code)) {
        if (active_code[0]) {
            std::string auth_code = "Active-Code: " + std::string(active_code);
            set_device_state(kDeviceStateActivating);
            send_device_state();
            send_stt(auth_code);
        }
        sleep(5);
    }

    set_device_state(kDeviceStateIdle);
    send_device_state();
    send_stt("设备已经激活");

    websocket_data_t ws_data;

        std::string websocket_url = http_data.websocket_url;
    std::string websocket_token = http_data.websocket_token;

    if (websocket_url.empty() || websocket_token.empty()) {
        std::cerr << "OTA websocket url/token is empty!" << std::endl;
        return -1;
    }

    std::string ws_no_protocol = websocket_url;
    if (ws_no_protocol.rfind("ws://", 0) == 0) {
        ws_no_protocol = ws_no_protocol.substr(5);
    } else if (ws_no_protocol.rfind("wss://", 0) == 0) {
        ws_no_protocol = ws_no_protocol.substr(6);
    }

    size_t slash_pos = ws_no_protocol.find('/');
    std::string host_port = slash_pos == std::string::npos ? ws_no_protocol : ws_no_protocol.substr(0, slash_pos);
    std::string ws_path = slash_pos == std::string::npos ? "/" : ws_no_protocol.substr(slash_pos);

    size_t colon_pos = host_port.find(':');
    std::string ws_host = colon_pos == std::string::npos ? host_port : host_port.substr(0, colon_pos);
    std::string ws_port = colon_pos == std::string::npos ? "80" : host_port.substr(colon_pos + 1);

    std::cout << "Use OTA websocket host: " << ws_host << std::endl;
    std::cout << "Use OTA websocket port: " << ws_port << std::endl;
    std::cout << "Use OTA websocket path: " << ws_path << std::endl;

    // 替换 ws_data.headers 中的 Device-Id 和 Client-Id
    std::ostringstream ws_headers_stream;
    ws_headers_stream << R"(
        {
            "Authorization": "Bearer )" << websocket_token << R"(",
            "Protocol-Version": "1",
            "Device-Id": ")" << mac << R"(",
            "Client-Id": ")" << uuid << R"("
        }
    )";
    ws_data.headers = ws_headers_stream.str();
    mcp_client_init_context("", mac, uuid);

    ws_data.hello = R"(
        {
            "type": "hello",
            "version": 1,
            "features": { "mcp": true },
            "transport": "websocket",
            "audio_params": {
                "format": "opus",
                "sample_rate": 16000,
                "channels": 1,
                "frame_duration": 60
            }
        })";

    ws_data.hostname = ws_host;
    ws_data.port = ws_port;
    ws_data.path = ws_path;  

    websocket_set_callbacks(process_opus_data_downloaded, process_txt_data_downloaded, &ws_data);
    websocket_start();

    while (1)
    {
        sleep(1);
    }
}
