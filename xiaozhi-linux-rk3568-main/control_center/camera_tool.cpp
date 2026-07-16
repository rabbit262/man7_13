#include "camera_tool.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static std::string env_str(const char *name, const char *fallback)
{
    const char *value = getenv(name);
    return (value && value[0]) ? std::string(value) : std::string(fallback);
}

static int env_int(const char *name, int fallback)
{
    const char *value = getenv(name);
    if (!value || !value[0]) {
        return fallback;
    }
    char *end = nullptr;
    long v = strtol(value, &end, 10);
    if (!end || *end != '\0') {
        return fallback;
    }
    return static_cast<int>(v);
}

static std::string shell_quote(const std::string& s)
{
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

static std::string upper_copy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

static std::string ffmpeg_pix_fmt_for(const std::string& v4l2_pixfmt)
{
    std::string p = upper_copy(v4l2_pixfmt);
    if (p == "UYVY") return "uyvy422";
    if (p == "YUYV") return "yuyv422";
    if (p == "NV12") return "nv12";
    if (p == "NV21") return "nv21";
    if (p == "NV16") return "nv16";
    if (p == "NV61") return "nv61";
    return "";
}

static bool read_file(const std::string& path, std::vector<uint8_t>& out, std::string& err)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        err = "open file failed: " + path;
        return false;
    }
    f.seekg(0, std::ios::end);
    std::streamoff size = f.tellg();
    if (size <= 0) {
        err = "empty file: " + path;
        return false;
    }
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (!f.read(reinterpret_cast<char*>(out.data()), size)) {
        err = "read file failed: " + path;
        return false;
    }
    return true;
}

static bool get_file_size(const std::string& path, long long& size, std::string& err)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        err = "stat file failed: " + path;
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
        err = "camera frame is not a non-empty regular file: " + path;
        return false;
    }
    size = static_cast<long long>(st.st_size);
    return true;
}

static long long expected_frame_bytes(const std::string& pixfmt, int width, int height)
{
    if (width <= 0 || height <= 0) return 0;
    const long long pixels = static_cast<long long>(width) * height;
    const std::string p = upper_copy(pixfmt);
    if (p == "UYVY" || p == "YUYV" || p == "NV16" || p == "NV61") {
        return pixels * 2;
    }
    if (p == "NV12" || p == "NV21") {
        return pixels * 3 / 2;
    }
    return 0;
}

static bool run_cmd(const std::string& cmd, std::string& err)
{
    int rc = system(cmd.c_str());
    if (rc == 0) return true;

    std::ostringstream oss;
    oss << "command failed";
    if (rc < 0) {
        oss << ", system_error=" << rc;
    } else if (WIFEXITED(rc)) {
        oss << ", exit_code=" << WEXITSTATUS(rc);
        if (WEXITSTATUS(rc) == 124) oss << " (timeout)";
    } else if (WIFSIGNALED(rc)) {
        oss << ", signal=" << WTERMSIG(rc);
    } else {
        oss << ", wait_status=" << rc;
    }
    oss << ", cmd=" << cmd;
    err = oss.str();
    return false;
}

bool camera_capture_jpeg(std::vector<uint8_t>& jpeg_out,
                         CameraPhotoMeta& meta,
                         std::string& err)
{
    const std::string device = env_str("XIAOZHI_CAMERA_DEVICE", "/dev/video11");
    const std::string pixfmt = upper_copy(env_str("XIAOZHI_CAMERA_PIXFMT", "UYVY"));
    const std::string ff_pixfmt = ffmpeg_pix_fmt_for(pixfmt);
    if (ff_pixfmt.empty()) {
        err = "unsupported camera pixfmt: " + pixfmt;
        return false;
    }

    const int src_w = env_int("XIAOZHI_CAMERA_WIDTH", 1920);
    const int src_h = env_int("XIAOZHI_CAMERA_HEIGHT", 1080);
    const int out_w = env_int("XIAOZHI_CAMERA_OUT_WIDTH", 1280);
    const int out_h = env_int("XIAOZHI_CAMERA_OUT_HEIGHT", 720);
    const int skip = env_int("XIAOZHI_CAMERA_SKIP_FRAMES", 5);
    const int jpeg_q = env_int("XIAOZHI_CAMERA_JPEG_Q", 5);
    const int max_bytes = env_int("XIAOZHI_CAMERA_MAX_BYTES", 5 * 1024 * 1024);
    const int cap_timeout = env_int("XIAOZHI_CAMERA_CAPTURE_TIMEOUT_SEC", 8);
    const int enc_timeout = env_int("XIAOZHI_CAMERA_ENCODE_TIMEOUT_SEC", 30);
    const int fallback_timeout = env_int("XIAOZHI_CAMERA_FALLBACK_TIMEOUT_SEC", 10);

    auto now = std::chrono::steady_clock::now().time_since_epoch();
    long long tick = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    std::string base = "/tmp/xiaozhi_camera_" + std::to_string(getpid()) + "_" + std::to_string(tick);
    std::string raw_path = base + ".raw";
    std::string jpg_path = base + ".jpg";

    std::ostringstream cap;
    cap << "timeout " << cap_timeout << "s "
        << "v4l2-ctl -d " << shell_quote(device) << " "
        << "--set-fmt-video=width=" << src_w << ",height=" << src_h << ",pixelformat=" << pixfmt << " "
        << "--stream-mmap=4 --stream-skip=" << skip << " --stream-count=1 "
        << "--stream-to=" << shell_quote(raw_path);

    std::cout << "[CAMERA] capture: " << cap.str() << std::endl;
    if (!run_cmd(cap.str(), err)) {
        std::remove(raw_path.c_str());
        std::remove(jpg_path.c_str());
        return false;
    }

    long long raw_bytes = 0;
    if (!get_file_size(raw_path, raw_bytes, err)) {
        std::remove(raw_path.c_str());
        std::remove(jpg_path.c_str());
        return false;
    }
    const long long expected_bytes = expected_frame_bytes(pixfmt, src_w, src_h);
    if (expected_bytes > 0 && raw_bytes < expected_bytes) {
        std::ostringstream oss;
        oss << "short camera frame: actual=" << raw_bytes
            << ", expected_at_least=" << expected_bytes
            << ", format=" << pixfmt
            << ", size=" << src_w << "x" << src_h;
        err = oss.str();
        std::remove(raw_path.c_str());
        std::remove(jpg_path.c_str());
        return false;
    }
    if (expected_bytes > 0 && raw_bytes != expected_bytes) {
        std::cerr << "[CAMERA] raw frame has padding/extra bytes: actual=" << raw_bytes
                  << ", packed_expected=" << expected_bytes << std::endl;
    } else {
        std::cout << "[CAMERA] raw bytes=" << raw_bytes << std::endl;
    }

    std::ostringstream enc;
    enc << "timeout " << enc_timeout << "s "
        << "ffmpeg -nostdin -y -hide_banner -loglevel error "
        << "-f rawvideo -pix_fmt " << ff_pixfmt << " "
        << "-s " << src_w << "x" << src_h << " "
        << "-framerate 1 "
        << "-i " << shell_quote(raw_path) << " "
        << "-an -sn -dn -vf scale=" << out_w << ":" << out_h
        << ":flags=fast_bilinear "
        << "-frames:v 1 -threads 2 -c:v mjpeg -pix_fmt yuvj420p "
        << "-q:v " << jpeg_q << " -f image2 "
        << shell_quote(jpg_path);

    std::cout << "[CAMERA] encode: " << enc.str() << std::endl;
    int actual_out_w = out_w;
    int actual_out_h = out_h;
    if (!run_cmd(enc.str(), err)) {
        // Scaling is the expensive stage on some RK images. Retry once at the
        // source resolution so a working camera still produces a photo when
        // the scaler/encoder combination exceeds the primary deadline.
        const std::string primary_error = err;
        std::remove(jpg_path.c_str());
        std::ostringstream fallback;
        fallback << "timeout " << fallback_timeout << "s "
                 << "ffmpeg -nostdin -y -hide_banner -loglevel error "
                 << "-f rawvideo -pix_fmt " << ff_pixfmt << " "
                 << "-s " << src_w << "x" << src_h << " -framerate 1 "
                 << "-i " << shell_quote(raw_path) << " "
                 << "-an -sn -dn -frames:v 1 -threads 2 "
                 << "-c:v mjpeg -pix_fmt yuvj420p -q:v " << jpeg_q
                 << " -f image2 " << shell_quote(jpg_path);
        std::cerr << "[CAMERA] primary encode failed; retrying without scale: "
                  << primary_error << std::endl;
        std::cout << "[CAMERA] encode fallback: " << fallback.str() << std::endl;
        std::string fallback_error;
        if (!run_cmd(fallback.str(), fallback_error)) {
            err = "primary={" + primary_error + "}; fallback={" + fallback_error + "}";
            std::remove(raw_path.c_str());
            std::remove(jpg_path.c_str());
            return false;
        }
        actual_out_w = src_w;
        actual_out_h = src_h;
    }

    if (!read_file(jpg_path, jpeg_out, err)) {
        std::remove(raw_path.c_str());
        std::remove(jpg_path.c_str());
        return false;
    }

    std::remove(raw_path.c_str());
    std::remove(jpg_path.c_str());

    if (max_bytes > 0 && jpeg_out.size() > static_cast<size_t>(max_bytes)) {
        err = "jpeg too large: " + std::to_string(jpeg_out.size());
        return false;
    }

    meta.device = device;
    meta.pixfmt = pixfmt;
    meta.source_width = src_w;
    meta.source_height = src_h;
    meta.output_width = actual_out_w;
    meta.output_height = actual_out_h;
    meta.jpeg_bytes = jpeg_out.size();

    std::cout << "[CAMERA] jpeg bytes=" << jpeg_out.size()
              << ", output=" << actual_out_w << "x" << actual_out_h << std::endl;
    return true;
}
