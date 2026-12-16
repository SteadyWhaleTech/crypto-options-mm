// 用途：基于 Boost.Asio、Boost.Beast 和 OpenSSL 实现永不永久阻塞的加密网络通信。
// 关键修复：
//   1) Boost.Beast 的 expires_after / timeout 仅对异步操作生效，因此 connect / handshake / HTTP 全部采用
//      async_* + io_context::run() 强制硬超时，杜绝半开 TCP / DNS / TLS 永久挂死；
//   2) WsClient 采用单持久 async_read 状态机 + ioc.poll() / run_for(timeout_ms)：收到 PING/NewSessionTicket 等
//      控制帧时自动异步响应且永不卡死事件循环，同时自动排空 Beast 内部 rd_buf 多帧粘包；
//   3) 连接失败绝不遗留僵尸 is_open()==true，close() 立即关底层 fd 并排空回调避免 UAF；
//   4) 4 槽位按主机隔离 TLS 1.3 Keep-Alive 池，正确处理 http/https、非默认端口 Host 头与空 body POST Content-Length。

#include "mm/tls.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <openssl/ssl.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#if defined(__linux__)
#include <netinet/tcp.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>

namespace mm {
namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

struct ParsedUrl {
    bool tls = true;
    std::string host;
    std::string port;
    std::string target;

    std::string host_header() const {
        const bool default_port = (tls && port == "443") || (!tls && port == "80");
        return default_port ? host : (host + ":" + port);
    }
};

ParsedUrl parse_url(const std::string& url) {
    ParsedUrl out;
    std::string rest = url;
    if (rest.rfind("wss://", 0) == 0 || rest.rfind("https://", 0) == 0) {
        out.tls = true;
        rest = rest.substr(rest.find("://") + 3);
        out.port = "443";
    } else if (rest.rfind("ws://", 0) == 0 || rest.rfind("http://", 0) == 0) {
        out.tls = false;
        rest = rest.substr(rest.find("://") + 3);
        out.port = "80";
    } else {
        throw std::runtime_error("unsupported url " + url);
    }
    const auto slash = rest.find('/');
    const auto query = rest.find('?');
    const auto host_end = std::min(slash == std::string::npos ? rest.size() : slash,
                                   query == std::string::npos ? rest.size() : query);
    std::string hostport = rest.substr(0, host_end);
    if (slash != std::string::npos && (query == std::string::npos || slash < query)) {
        out.target = rest.substr(slash);
    } else if (query != std::string::npos) {
        out.target = "/" + rest.substr(query);
    } else {
        out.target = "/";
    }
    const auto colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        out.port = hostport.substr(colon + 1);
        hostport = hostport.substr(0, colon);
    }
    out.host = hostport;
    if (out.target.empty()) out.target = "/";
    return out;
}

inline void enable_quickack(int fd) {
#if defined(__linux__) && defined(TCP_QUICKACK)
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#else
    (void)fd;
#endif
}

inline void tune_low_latency_socket(int fd, int busy_poll_us = 0) {
    if (fd < 0) return;
    enable_quickack(fd);
    int rcv = 4 * 1024 * 1024;
    int snd = 1 * 1024 * 1024;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
    // 硬内核收发超时兜底，防止任意极端情况下阻塞调用挂死
    timeval tv_snd{10, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));
#if defined(IPTOS_LOWDELAY)
    int tos = IPTOS_LOWDELAY;
    (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#endif
#if defined(__linux__) && defined(SO_BUSY_POLL)
    if (busy_poll_us > 0) {
        (void)::setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &busy_poll_us, sizeof(busy_poll_us));
    }
#else
    (void)busy_poll_us;
#endif
}

/// 带真实异步超时的 TCP 连接（支持 HTTPS_PROXY CONNECT 隧道）。
inline void async_connect_tcp_maybe_proxy(net::io_context& ioc,
                                          beast::tcp_stream& stream,
                                          const std::string& target_host,
                                          const std::string& target_port,
                                          std::chrono::seconds timeout) {
    const char* penv = std::getenv("HTTPS_PROXY");
    if (!penv || !*penv) penv = std::getenv("https_proxy");

    auto run_connect = [&](const std::string& h, const std::string& p) {
        tcp::resolver resolver{ioc};
        beast::error_code ec;
        tcp::resolver::results_type results;
        net::steady_timer timer{ioc, timeout};
        bool timed_out = false;
        timer.async_wait([&](const beast::error_code& tec) {
            if (!tec) {
                timed_out = true;
                resolver.cancel();
                stream.cancel();
            }
        });
        resolver.async_resolve(h, p, [&](const beast::error_code& rec, tcp::resolver::results_type res) {
            if (rec) {
                ec = rec;
                timer.cancel();
                return;
            }
            results = std::move(res);
            stream.expires_after(timeout);
            stream.async_connect(results, [&](const beast::error_code& cec, const tcp::resolver::results_type::endpoint_type&) {
                ec = cec;
                timer.cancel();
            });
        });
        ioc.restart();
        ioc.run();
        if (timed_out) throw std::runtime_error("tcp connect timeout to " + h + ":" + p);
        if (ec) throw beast::system_error(ec);
    };

    if (penv && *penv) {
        std::string pstr(penv);
        if (pstr.find("://") == std::string::npos) pstr = "http://" + pstr;
        const ParsedUrl proxy = parse_url(pstr);
        run_connect(proxy.host, proxy.port);
        const std::string req = "CONNECT " + target_host + ":" + target_port +
                                " HTTP/1.1\r\nHost: " + target_host + ":" + target_port + "\r\n\r\n";
        beast::flat_buffer buf;
        http::response_parser<http::empty_body> parser;
        parser.skip(true);
        beast::error_code ec;
        stream.expires_after(timeout);
        net::async_write(stream, net::buffer(req), [&](const beast::error_code& wec, std::size_t) {
            if (wec) { ec = wec; return; }
            http::async_read_header(stream, buf, parser, [&](const beast::error_code& rec, std::size_t) {
                ec = rec;
            });
        });
        ioc.restart();
        ioc.run();
        if (ec) throw beast::system_error(ec);
        if (parser.get().result_int() != 200) {
            throw std::runtime_error("proxy CONNECT failed: HTTP " +
                                     std::to_string(parser.get().result_int()));
        }
    } else {
        run_connect(target_host, target_port);
    }
}

}  // namespace

struct WsClient::Impl {
    net::io_context ioc;
    ssl::context ctx{ssl::context::tls_client};
    std::unique_ptr<websocket::stream<beast::ssl_stream<beast::tcp_stream>>> ws;
    beast::flat_buffer read_buf;
    int busy_poll_us = 0;
    bool read_armed = false;
    bool has_frame = false;
    bool eof_or_error = false;
    std::string last_error;
    std::string host;

    Impl() {
        ctx.set_default_verify_paths();
        ctx.set_verify_mode(ssl::verify_peer);
        read_buf.reserve(64 * 1024);
    }

    void arm_read() {
        if (!ws || read_armed || has_frame || eof_or_error) return;
        read_buf.clear();
        read_armed = true;
        ws->async_read(read_buf, [this](const beast::error_code& ec, std::size_t) {
            read_armed = false;
            if (ec) {
                eof_or_error = true;
                last_error = ec.message();
            } else {
                has_frame = true;
            }
        });
    }

    void pump_nonblock() {
        if (!ws) return;
        if (ioc.stopped()) ioc.restart();
        ioc.poll();
    }
};

WsClient::WsClient() : impl_(new Impl) {}

WsClient::~WsClient() {
    close();
    delete impl_;
}

void WsClient::set_busy_poll_us(int us) {
    if (impl_) impl_->busy_poll_us = us > 0 ? us : 0;
}

void WsClient::connect(const std::string& url) { connect(url, 16 * 1024 * 1024); }

void WsClient::connect(const std::string& url, std::size_t max_message_bytes) {
    close();
    const ParsedUrl parsed = parse_url(url);
    if (!parsed.tls) throw std::runtime_error("websocket requires tls");

    // 局部构造，全部握手成功后才移交 impl_->ws，绝不遗留僵尸 is_open()==true
    auto stream = std::make_unique<websocket::stream<beast::ssl_stream<beast::tcp_stream>>>(impl_->ioc, impl_->ctx);
    auto& lowest = beast::get_lowest_layer(*stream);
    constexpr auto kTimeout = std::chrono::seconds(10);

    async_connect_tcp_maybe_proxy(impl_->ioc, lowest, parsed.host, parsed.port, kTimeout);
    lowest.socket().set_option(tcp::no_delay(true));
    tune_low_latency_socket(lowest.socket().native_handle(), impl_->busy_poll_us);

    if (!SSL_set_tlsext_host_name(stream->next_layer().native_handle(), parsed.host.c_str())) {
        throw std::runtime_error("sni failed");
    }
    stream->next_layer().set_verify_callback(ssl::host_name_verification(parsed.host));

    // 异步 TLS 握手 + 真实 10s 超时
    {
        beast::error_code ec;
        lowest.expires_after(kTimeout);
        stream->next_layer().async_handshake(ssl::stream_base::client, [&](const beast::error_code& hec) {
            ec = hec;
        });
        impl_->ioc.restart();
        impl_->ioc.run();
        if (ec) throw beast::system_error(ec);
    }

    lowest.expires_never();
    stream->read_message_max(max_message_bytes);
    const std::string host_hdr = parsed.host_header();
    websocket::stream_base::timeout opt;
    opt.handshake_timeout = std::chrono::seconds(15);
    opt.idle_timeout = websocket::stream_base::none();
    opt.keep_alive_pings = false;
    stream->set_option(opt);

    // 异步 WS Upgrade 握手（此时 opt.handshake_timeout 真实生效！）
    {
        beast::error_code ec;
        stream->async_handshake(host_hdr, parsed.target, [&](const beast::error_code& wec) {
            ec = wec;
        });
        impl_->ioc.restart();
        impl_->ioc.run();
        if (ec) throw beast::system_error(ec);
    }

    impl_->host = host_hdr;
    impl_->read_armed = false;
    impl_->has_frame = false;
    impl_->eof_or_error = false;
    impl_->last_error.clear();
    impl_->ws = std::move(stream);
}

void WsClient::send_text(std::string_view text) {
    if (!impl_->ws) throw std::runtime_error("websocket not connected");
    impl_->ws->text(true);
    bool write_done = false;
    beast::error_code write_ec;
    net::steady_timer timer{impl_->ioc, std::chrono::seconds(5)};
    bool write_timeout = false;
    timer.async_wait([&](const beast::error_code& tec) {
        if (!tec && !write_done) {
            write_timeout = true;
            beast::error_code cec;
            beast::get_lowest_layer(*impl_->ws).socket().close(cec);
        }
    });
    impl_->ws->async_write(net::buffer(text.data(), text.size()), [&](const beast::error_code& ec, std::size_t) {
        write_ec = ec;
        write_done = true;
        timer.cancel();
    });
    while (!write_done) {
        if (impl_->ioc.stopped()) impl_->ioc.restart();
        impl_->ioc.run_one();
    }
    if (write_timeout) {
        close();
        throw std::runtime_error("websocket send_text timeout");
    }
    if (write_ec) {
        close();
        throw beast::system_error(write_ec);
    }
}

bool WsClient::poll_ready() {
    if (!impl_ || !impl_->ws) return false;
    if (impl_->has_frame || impl_->eof_or_error) return true;
    impl_->arm_read();
    impl_->pump_nonblock();
    return impl_->has_frame || impl_->eof_or_error || tls_pending();
}

bool WsClient::read_text_view(std::string_view& out, bool& timed_out, int timeout_ms) {
    timed_out = false;
    out = {};
    if (!impl_ || !impl_->ws) return false;
    if (impl_->eof_or_error) {
        close();
        return false;
    }
    if (!impl_->has_frame) {
        impl_->arm_read();
        impl_->pump_nonblock();
    }
    if (!impl_->has_frame && !impl_->eof_or_error && timeout_ms > 0) {
        if (impl_->ioc.stopped()) impl_->ioc.restart();
        impl_->ioc.run_for(std::chrono::milliseconds(timeout_ms));
    }
    if (impl_->eof_or_error) {
        close();
        return false;
    }
    if (!impl_->has_frame) {
        // 超时绝不取消挂起中的 async_read（保持 WS 状态机完整、绝不卡死其他连接）
        timed_out = true;
        return false;
    }
    impl_->has_frame = false;
    enable_quickack(native_fd());
    if (!impl_->ws->got_text() && !impl_->ws->got_binary()) {
        timed_out = true;
        return false;
    }
    const auto data = impl_->read_buf.data();
    out = std::string_view(static_cast<const char*>(data.data()), data.size());
    return true;
}

bool WsClient::read_text(std::string& out, bool& timed_out, int timeout_ms) {
    std::string_view sv;
    if (!read_text_view(sv, timed_out, timeout_ms)) return false;
    out.assign(sv.data(), sv.size());
    return true;
}

void WsClient::close() {
    if (!impl_ || !impl_->ws) return;
    // 立即关闭底层 TCP 套接字，取消挂起中的 async_read 并排空回调，绝不阻塞等待死端 Close 帧
    beast::error_code ec;
    auto& lowest = beast::get_lowest_layer(*impl_->ws);
    lowest.cancel();
    lowest.socket().shutdown(tcp::socket::shutdown_both, ec);
    lowest.socket().close(ec);
    if (impl_->read_armed) {
        if (impl_->ioc.stopped()) impl_->ioc.restart();
        impl_->ioc.run_for(std::chrono::milliseconds(50));
    }
    impl_->ws.reset();
    impl_->read_armed = false;
    impl_->has_frame = false;
    impl_->eof_or_error = false;
}

bool WsClient::is_open() const { return impl_ && impl_->ws != nullptr && !impl_->eof_or_error; }

int WsClient::native_fd() const {
    if (!impl_ || !impl_->ws) return -1;
    auto& lowest = beast::get_lowest_layer(*impl_->ws);
    if (!lowest.socket().is_open()) return -1;
    return lowest.socket().native_handle();
}

bool WsClient::tls_pending() const {
    if (!impl_ || !impl_->ws) return false;
    if (impl_->has_frame || impl_->eof_or_error) return true;
    return SSL_pending(impl_->ws->next_layer().native_handle()) > 0;
}

WsFrameView read_frame_view(WsClient& ws, int timeout_ms) {
    WsFrameView out;
    bool timed_out = false;
    try {
        if (!ws.read_text_view(out.text, timed_out, timeout_ms)) {
            out.kind = timed_out ? WsReadKind::Timeout : WsReadKind::Closed;
            return out;
        }
        out.kind = WsReadKind::Message;
    } catch (...) {
        out.kind = WsReadKind::Closed;
    }
    return out;
}

WsMessage read_frame(WsClient& ws, int timeout_ms) {
    WsMessage out;
    bool timed_out = false;
    try {
        if (!ws.read_text(out.text, timed_out, timeout_ms)) {
            if (timed_out) out.kind = WsReadKind::Timeout;
            else {
                out.kind = WsReadKind::Closed;
                out.error = "socket closed";
            }
            return out;
        }
        out.kind = WsReadKind::Message;
    } catch (const std::exception& ex) {
        out.kind = WsReadKind::Closed;
        out.error = ex.what();
    }
    return out;
}

void wait_sockets(WsClient* const* sockets, int count, int timeout_ms, bool* ready) {
    if (count > 8) count = 8;
    for (int i = 0; i < count; ++i) ready[i] = false;
    pollfd fds[8];
    int index[8];
    int nfds = 0;
    bool buffered = false;
    for (int i = 0; i < count; ++i) {
        WsClient* ws = sockets[i];
        if (!ws || !ws->is_open()) continue;
        // 先非阻塞泵送 Beast 内部 rd_buf 与 OpenSSL 缓冲区，彻底消除多帧粘包漏唤醒
        if (ws->poll_ready()) {
            ready[i] = true;
            buffered = true;
            continue;
        }
        const int fd = ws->native_fd();
        if (fd < 0) continue;
        fds[nfds].fd = fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        index[nfds] = i;
        ++nfds;
    }
    if (nfds == 0) {
        if (!buffered && timeout_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
        return;
    }
    const int waited = ::poll(fds, static_cast<nfds_t>(nfds), buffered ? 0 : timeout_ms);
    if (waited <= 0) return;
    for (int k = 0; k < nfds; ++k) {
        if (fds[k].revents & (POLLIN | POLLERR | POLLHUP)) ready[index[k]] = true;
    }
}

struct KeepAliveConn {
    net::io_context ioc;
    ssl::context ctx{ssl::context::tls_client};
    std::unique_ptr<beast::ssl_stream<beast::tcp_stream>> tls_stream;
    std::unique_ptr<beast::tcp_stream> plain_stream;
    std::string host;
    std::string port;
    bool tls = true;
    uint64_t last_use = 0;

    KeepAliveConn() {
        ctx.set_default_verify_paths();
        ctx.set_verify_mode(ssl::verify_peer);
    }

    void reset() {
        if (tls_stream) {
            beast::error_code ec;
            beast::get_lowest_layer(*tls_stream).socket().close(ec);
            tls_stream.reset();
        }
        if (plain_stream) {
            beast::error_code ec;
            plain_stream->socket().close(ec);
            plain_stream.reset();
        }
        host.clear();
        port.clear();
    }

    bool is_alive(const std::string& h, const std::string& p, bool use_tls) const {
        if (host != h || port != p || tls != use_tls) return false;
        if (use_tls) return tls_stream && beast::get_lowest_layer(*tls_stream).socket().is_open();
        return plain_stream && plain_stream->socket().is_open();
    }

    void ensure(const std::string& h, const std::string& p, bool use_tls) {
        if (is_alive(h, p, use_tls)) return;
        reset();
        constexpr auto kTimeout = std::chrono::seconds(15);
        if (use_tls) {
            auto s = std::make_unique<beast::ssl_stream<beast::tcp_stream>>(ioc, ctx);
            auto& lowest = beast::get_lowest_layer(*s);
            async_connect_tcp_maybe_proxy(ioc, lowest, h, p, kTimeout);
            lowest.socket().set_option(tcp::no_delay(true));
            tune_low_latency_socket(lowest.socket().native_handle(), 0);
            if (!SSL_set_tlsext_host_name(s->native_handle(), h.c_str())) {
                throw std::runtime_error("sni failed");
            }
            s->set_verify_callback(ssl::host_name_verification(h));
            beast::error_code ec;
            lowest.expires_after(kTimeout);
            s->async_handshake(ssl::stream_base::client, [&](const beast::error_code& hec) { ec = hec; });
            ioc.restart();
            ioc.run();
            if (ec) throw beast::system_error(ec);
            tls_stream = std::move(s);
        } else {
            auto s = std::make_unique<beast::tcp_stream>(ioc);
            async_connect_tcp_maybe_proxy(ioc, *s, h, p, kTimeout);
            s->socket().set_option(tcp::no_delay(true));
            tune_low_latency_socket(s->socket().native_handle(), 0);
            plain_stream = std::move(s);
        }
        host = h;
        port = p;
        tls = use_tls;
    }
};

/// 4 槽位按主机隔离的 TLS 1.3 Keep-Alive 连接池：同时保活 eapi + fapi + okx + bitget，所有请求均受 15s 硬异步超时保护。
struct KeepAlivePool {
    static constexpr std::size_t kSlots = 4;
    KeepAliveConn slots[kSlots];
    uint64_t clock = 0;

    KeepAliveConn& acquire(const std::string& h, const std::string& p, bool use_tls) {
        ++clock;
        std::size_t lru = 0;
        for (std::size_t i = 0; i < kSlots; ++i) {
            if (slots[i].is_alive(h, p, use_tls)) {
                slots[i].last_use = clock;
                return slots[i];
            }
            if (slots[i].last_use < slots[lru].last_use) lru = i;
        }
        slots[lru].last_use = clock;
        return slots[lru];
    }
};

HttpResponse https_request(std::string_view method, const std::string& url,
                           const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body) {
    HttpResponse response;
    thread_local KeepAlivePool multi_pool;
    KeepAliveConn* active_pool = nullptr;
    try {
        const ParsedUrl parsed = parse_url(url);
        KeepAliveConn& pool = multi_pool.acquire(parsed.host, parsed.port, parsed.tls);
        active_pool = &pool;
        const bool idempotent = (method == "GET" || method == "HEAD");
        constexpr auto kTimeout = std::chrono::seconds(15);

        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool reused = pool.is_alive(parsed.host, parsed.port, parsed.tls);
            pool.ensure(parsed.host, parsed.port, parsed.tls);

            http::request<http::string_body> req{http::string_to_verb(std::string(method)), parsed.target, 11};
            req.set(http::field::host, parsed.host_header());
            req.set(http::field::user_agent, "cex-mm");
            req.set(http::field::accept, "application/json");
            req.set(http::field::connection, "keep-alive");
            for (const auto& header : headers) req.set(header.first, header.second);
            if (!body.empty()) {
                req.body() = std::string(body);
                req.prepare_payload();
            } else if (method == "POST" || method == "PUT" || method == "DELETE") {
                req.prepare_payload();
            }

            beast::error_code wec, rec;
            beast::flat_buffer buffer;
            http::response<http::string_body> res;

            if (parsed.tls) {
                beast::get_lowest_layer(*pool.tls_stream).expires_after(kTimeout);
                http::async_write(*pool.tls_stream, req, [&](const beast::error_code& ec, std::size_t) {
                    wec = ec;
                    if (ec) return;
                    beast::get_lowest_layer(*pool.tls_stream).expires_after(kTimeout);
                    http::async_read(*pool.tls_stream, buffer, res, [&](const beast::error_code& ec2, std::size_t) {
                        rec = ec2;
                    });
                });
            } else {
                pool.plain_stream->expires_after(kTimeout);
                http::async_write(*pool.plain_stream, req, [&](const beast::error_code& ec, std::size_t) {
                    wec = ec;
                    if (ec) return;
                    pool.plain_stream->expires_after(kTimeout);
                    http::async_read(*pool.plain_stream, buffer, res, [&](const beast::error_code& ec2, std::size_t) {
                        rec = ec2;
                    });
                });
            }
            pool.ioc.restart();
            pool.ioc.run();

            if (wec) {
                pool.reset();
                if (attempt == 0 && (reused || idempotent)) continue;
                response.error = wec.message();
                return response;
            }
            if (rec) {
                pool.reset();
                // 绝不盲目重试已写出的非幂等 POST（防止重复下单）
                if (attempt == 0 && idempotent && reused) continue;
                response.error = rec.message();
                return response;
            }
            if (!res.keep_alive()) pool.reset();
            response.status = static_cast<int>(res.result_int());
            response.body = std::move(res.body());
            return response;
        }
    } catch (const std::exception& ex) {
        if (active_pool) active_pool->reset();
        response.error = ex.what();
    }
    return response;
}

}  // namespace mm
