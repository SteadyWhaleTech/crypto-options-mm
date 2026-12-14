// 用途：声明 HTTPS 请求与加密 WebSocket 通信的公共接口。
// 定义响应和读取结果类型，提供连接、收发、关闭及多套接字等待能力。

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

    void connect(const std::string& url);
    void connect(const std::string& url, std::size_t max_message_bytes);
    void send_text(std::string_view text);
    /// `timeout_ms` of 0 waits. On timeout, returns false and sets `timed_out`.
    bool read_text(std::string& out, bool& timed_out, int timeout_ms);
    void close();
    bool is_open() const;
    /// TCP socket, or -1 when the client is closed.
    int native_fd() const;
    /// True when OpenSSL already holds bytes that `poll` on the TCP socket will not see.
    bool tls_pending() const;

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

WsMessage read_frame(WsClient& ws, int timeout_ms);

/// `ready[i]` is set when `sockets[i]` has a frame to read. Null entries are skipped.
/// At most 8 sockets. A closed set sleeps for `timeout_ms` instead of spinning.
void wait_sockets(WsClient* const* sockets, int count, int timeout_ms, bool* ready);

}  // namespace mm
