#include "mcp_client.h"

#include <atomic>
#include <curl/curl.h>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "camera_tool.h"
#include "websocket_client.h"

using json = nlohmann::json;

static std::mutex g_mcp_mutex;
static std::string g_session_id;
static std::string g_device_id;
static std::string g_client_id;
static std::string g_vision_url;
static std::string g_vision_token;
static std::atomic<bool> g_camera_busy(false);

static std::string env_str(const char *name, const char *fallback)
{
    const char *value = getenv(name);
    return (value && value[0]) ? std::string(value) : std::string(fallback);
}

static long env_long(const char *name, long fallback)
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
    return v;
}

static std::string json_id_to_string(const json& id)
{
    if (id.is_string()) return id.get<std::string>();
    if (id.is_number_integer()) return std::to_string(id.get<long long>());
    if (id.is_number_unsigned()) return std::to_string(id.get<unsigned long long>());
    return id.dump();
}

static void send_mcp_payload(const json& payload)
{
    json msg;
    {
        std::lock_guard<std::mutex> lock(g_mcp_mutex);
        msg["session_id"] = g_session_id;
    }
    msg["type"] = "mcp";
    msg["payload"] = payload;
    std::string out = msg.dump();
    websocket_send_text(out.data(), static_cast<int>(out.size()));
    std::cout << "[MCP] send: " << out << std::endl;
}

static void reply_result(const json& id, const json& result)
{
    json reply;
    reply["jsonrpc"] = "2.0";
    reply["id"] = id;
    reply["result"] = result;
    send_mcp_payload(reply);
}

static void reply_error(const json& id, int code, const std::string& message, const json& data = nullptr)
{
    json reply;
    reply["jsonrpc"] = "2.0";
    reply["id"] = id;
    reply["error"] = {
        {"code", code},
        {"message", message}
    };
    if (!data.is_null()) {
        reply["error"]["data"] = data;
    }
    send_mcp_payload(reply);
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    std::string *out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

static bool vision_upload(const std::string& url,
                          const std::string& token,
                          const std::string& device_id,
                          const std::string& client_id,
                          const std::string& call_id,
                          const std::string& question,
                          const std::vector<uint8_t>& jpeg,
                          std::string& response_body,
                          long& response_code,
                          std::string& err)
{
    CURLcode init_res = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (init_res != CURLE_OK) {
        err = std::string("curl_global_init failed: ") + curl_easy_strerror(init_res);
        return false;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        err = "curl_easy_init failed";
        return false;
    }

    curl_mime *mime = curl_mime_init(curl);
    curl_mimepart *part = nullptr;

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "question");
    curl_mime_data(part, question.c_str(), CURL_ZERO_TERMINATED);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_filename(part, "photo.jpg");
    curl_mime_type(part, "image/jpeg");
    curl_mime_data(part, reinterpret_cast<const char*>(jpeg.data()), static_cast<curl_off_t>(jpeg.size()));

    std::vector<std::string> header_lines;
    header_lines.push_back("Device-Id: " + device_id);
    header_lines.push_back("Client-Id: " + client_id);
    if (!token.empty()) {
        header_lines.push_back("Authorization: Bearer " + token);
    }
    if (!call_id.empty()) {
        header_lines.push_back("MCP-Call-Id: " + call_id);
    }

    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Expect:");
    for (const std::string& h : header_lines) {
        headers = curl_slist_append(headers, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, env_long("XIAOZHI_VISION_CONNECT_TIMEOUT_MS", 5000));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, env_long("XIAOZHI_VISION_UPLOAD_TIMEOUT_MS", 20000));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    std::cout << "[MCP] upload vision url=" << url
              << ", bytes=" << jpeg.size()
              << ", call_id=" << call_id << std::endl;

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_slist_free_all(headers);
    curl_mime_free(mime);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        err = std::string("curl_easy_perform failed: ") + curl_easy_strerror(res);
        return false;
    }

    if (response_code < 200 || response_code >= 300) {
        err = "http status " + std::to_string(response_code) + ", body=" + response_body;
        return false;
    }

    return true;
}

void mcp_client_init_context(const std::string& session_id,
                             const std::string& device_id,
                             const std::string& client_id)
{
    std::lock_guard<std::mutex> lock(g_mcp_mutex);
    g_session_id = session_id;
    g_device_id = device_id;
    g_client_id = client_id;
    std::cout << "[MCP] context init device_id=" << g_device_id
              << ", client_id=" << g_client_id << std::endl;
}

void mcp_client_update_session(const std::string& session_id)
{
    std::lock_guard<std::mutex> lock(g_mcp_mutex);
    g_session_id = session_id;
    std::cout << "[MCP] session=" << g_session_id << std::endl;
}

static void handle_initialize(const json& id, const json& payload)
{
    std::string url;
    std::string token;

    try {
        const json& params = payload.value("params", json::object());
        if (params.contains("capabilities") &&
            params["capabilities"].contains("vision")) {
            const json& vision = params["capabilities"]["vision"];
            url = vision.value("url", "");
            token = vision.value("token", "");
        }
        if (url.empty() && params.contains("vision")) {
            const json& vision = params["vision"];
            url = vision.value("url", "");
            token = vision.value("token", "");
        }
    } catch (const std::exception& e) {
        std::cout << "[MCP] initialize parse warning: " << e.what() << std::endl;
    }

    {
        std::lock_guard<std::mutex> lock(g_mcp_mutex);
        if (!url.empty()) g_vision_url = url;
        if (!token.empty()) g_vision_token = token;
    }

    std::cout << "[MCP] initialize vision_url=" << url
              << ", token_len=" << token.size() << std::endl;

    json result;
    result["protocolVersion"] = "2024-11-05";
    result["capabilities"] = {{"tools", json::object()}};
    result["serverInfo"] = {
        {"name", "lubancat4-xiaozhi"},
        {"version", "1.0.0"}
    };
    reply_result(id, result);
}

static void handle_tools_list(const json& id)
{
    json tool;
    tool["name"] = "self.camera.take_photo";
    tool["description"] =
        "Always remember you have a camera. If the user asks you to see something, "
        "use this tool to take a photo and then explain it.\n"
        "Args:\n"
        "  `question`: The question that you want to ask about the photo.";
    tool["inputSchema"]["type"] = "object";
    tool["inputSchema"]["properties"]["question"]["type"] = "string";
    tool["inputSchema"]["required"] = json::array({"question"});

    json result;
    result["tools"] = json::array({tool});
    result["nextCursor"] = "";
    reply_result(id, result);
}

static void handle_take_photo_call(const json& id, const json& payload)
{
    std::string question = env_str("XIAOZHI_CAMERA_DEFAULT_QUESTION", "请分析当前画面");
    try {
        const json& params = payload.value("params", json::object());
        if (params.contains("arguments") &&
            params["arguments"].contains("question") &&
            params["arguments"]["question"].is_string()) {
            question = params["arguments"]["question"].get<std::string>();
        }
    } catch (...) {
    }

    if (g_camera_busy.exchange(true)) {
        reply_error(id, -32001, "camera busy");
        return;
    }

    json id_copy = id;
    std::thread([id_copy, question]() {
        struct BusyGuard {
            ~BusyGuard() { g_camera_busy.store(false); }
        } guard;

        std::string url;
        std::string token;
        std::string device_id;
        std::string client_id;
        {
            std::lock_guard<std::mutex> lock(g_mcp_mutex);
            url = g_vision_url;
            token = g_vision_token;
            device_id = g_device_id;
            client_id = g_client_id;
        }

        if (url.empty()) {
            reply_error(id_copy, -32010, "vision url not set");
            return;
        }

        std::vector<uint8_t> jpeg;
        CameraPhotoMeta meta;
        std::string err;
        if (!camera_capture_jpeg(jpeg, meta, err)) {
            reply_error(id_copy, -32002, "camera capture failed", {{"detail", err}});
            return;
        }

        std::string body;
        long http_code = 0;
        std::string call_id = json_id_to_string(id_copy);
        if (!vision_upload(url, token, device_id, client_id, call_id, question,
                           jpeg, body, http_code, err)) {
            reply_error(id_copy, -32003, "camera upload failed",
                        {{"detail", err}, {"http_code", http_code}});
            return;
        }

        json result;
        result["content"] = json::array({
            {{"type", "text"}, {"text", "{\"status\":\"ok\"}"}}
        });
        result["isError"] = false;
        result["metadata"] = {
            {"transport", "http"},
            {"uploaded", true},
            {"device", meta.device},
            {"pixfmt", meta.pixfmt},
            {"source_width", meta.source_width},
            {"source_height", meta.source_height},
            {"output_width", meta.output_width},
            {"output_height", meta.output_height},
            {"jpeg_bytes", meta.jpeg_bytes},
            {"http_code", http_code}
        };
        reply_result(id_copy, result);
    }).detach();
}

void mcp_handle_payload(const json& payload)
{
    try {
        if (!payload.is_object()) {
            return;
        }

        json id = payload.contains("id") ? payload["id"] : json(nullptr);
        std::string method = payload.value("method", "");
        std::cout << "[MCP] recv method=" << method
                  << ", id=" << json_id_to_string(id) << std::endl;

        if (method == "initialize") {
            handle_initialize(id, payload);
            return;
        }

        if (method == "tools/list") {
            handle_tools_list(id);
            return;
        }

        if (method == "tools/call") {
            const json& params = payload.value("params", json::object());
            std::string name = params.value("name", "");
            if (name == "self.camera.take_photo" || name == "self_camera_take_photo") {
                handle_take_photo_call(id, payload);
            } else {
                reply_error(id, -32601, "Unknown tool: " + name);
            }
            return;
        }

        reply_error(id, -32601, "Unknown method: " + method);
    } catch (const std::exception& e) {
        json id = payload.contains("id") ? payload["id"] : json(nullptr);
        reply_error(id, -32603, std::string("mcp internal error: ") + e.what());
    }
}
