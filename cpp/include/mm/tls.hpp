// 用途：声明 HTTPS 请求与加密 WebSocket 通信的公共接口。
// 提供多主机 TLS 1.3 Keep-Alive 池（真实异步超时防卡死）、持久异步零拷贝 WS 读帧视图（read_frame_view）与多套接字等待能力。

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mm {

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string error;
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

HttpResponse https_request(std::string_view method, const std::string& url,
                           const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body);

class WsClient {
public:
    WsClient();
    ~WsClient();
    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    /// 可选配置 Linux SO_BUSY_POLL 微秒数（在 connect() 前调用；0 表示默认关闭）。
    void set_busy_poll_us(int us);

    void connect(const std::string& url);
    void connect(const std::string& url, std::size_t max_message_bytes);
    void send_text(std::string_view text);
    /// 零拷贝读取 WS 文本帧视图（基于持久异步读，绝不因控制帧/静默连接永久阻塞）。
    bool read_text_view(std::string_view& out, bool& timed_out, int timeout_ms);
    /// `timeout_ms` of 0 checks immediately without blocking. On timeout, returns false and sets `timed_out`.
    bool read_text(std::string& out, bool& timed_out, int timeout_ms);
    void close();
    bool is_open() const;
    /// TCP socket, or -1 when the client is closed.
    int native_fd() const;
    /// True when OpenSSL, Beast rd_buf, or completed async_read already holds data/EOF.
    bool tls_pending() const;
    /// Non-blocking poll of internal io_context; returns true if a frame or EOF is immediately ready.
    bool poll_ready();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

enum class WsReadKind { Message, Timeout, Closed };

struct WsMessage {
    WsReadKind kind = WsReadKind::Closed;
    std::string text;
    std::string error;
};

struct WsFrameView {
    WsReadKind kind = WsReadKind::Closed;
    std::string_view text;
};

WsMessage read_frame(WsClient& ws, int timeout_ms);
/// 热路径零堆分配读帧：返回指向 WsClient 内部平铺缓冲区的 string_view，无 malloc/memcpy。
WsFrameView read_frame_view(WsClient& ws, int timeout_ms);

/// `ready[i]` is set when `sockets[i]` has a frame or EOF ready. Null entries are skipped.
/// At most 8 sockets. A closed set sleeps for `timeout_ms` instead of spinning.
void wait_sockets(WsClient* const* sockets, int count, int timeout_ms, bool* ready);

}  // namespace mm
