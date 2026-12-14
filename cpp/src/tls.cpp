// 用途：基于 Boost.Asio、Boost.Beast 和 OpenSSL 实现加密网络通信。
// 提供 HTTPS 请求、WebSocket 连接与收发，以及多套接字等待和超时处理。

#include "mm/tls.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <openssl/ssl.h>

#include <poll.h>
#if defined(__linux__)
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

#include <cerrno>
#include <chrono>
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
};

ParsedUrl parse_url(const std::string& url) {
    ParsedUrl out;
    std::string rest = url;
    if (rest.rfind("wss://", 0) == 0 || rest.rfind("https://", 0) == 0) {
        out.tls = true;
        rest = rest.substr(rest.find("://") + 3);
        out.port = rest.rfind("wss://", 0) == 0 ? "443" : "443";
    } else if (rest.rfind("ws://", 0) == 0 || rest.rfind("http://", 0) == 0) {
        out.tls = false;
        rest = rest.substr(rest.find("://") + 3);
        out.port = "80";
    } else {
        throw std::runtime_error("unsupported url " + url);
    }
    if (url.rfind("wss://", 0) == 0 || url.rfind("https://", 0) == 0) out.port = "443";
    const auto slash = rest.find('/');
    const auto query = rest.find('?');
    const auto host_end = slash == std::string::npos ? rest.size() : slash;
    std::string hostport = rest.substr(0, host_end);
    out.target = slash == std::string::npos ? "/" : rest.substr(slash);
    if (query != std::string::npos && slash == std::string::npos) out.target = "/" + rest.substr(query);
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

inline void connect_tcp_maybe_proxy(net::io_context& ioc,
                                    beast::tcp_stream& stream,
                                    const std::string& target_host,
                                    const std::string& target_port) {
    const char* penv = std::getenv("HTTPS_PROXY");
    if (!penv || !*penv) penv = std::getenv("https_proxy");
    tcp::resolver resolver{ioc};
    if (penv && *penv) {
        const ParsedUrl proxy = parse_url(penv);
        stream.connect(resolver.resolve(proxy.host, proxy.port));
        const std::string req = "CONNECT " + target_host + ":" + target_port +
                                " HTTP/1.1\r\nHost: " + target_host + ":" + target_port + "\r\n\r\n";
        net::write(stream, net::buffer(req));
        beast::flat_buffer buf;
        http::response_parser<http::empty_body> parser;
        parser.skip(true);
        http::read_header(stream, buf, parser);
        if (parser.get().result_int() != 200) {
            throw std::runtime_error("proxy CONNECT failed: HTTP " +
                                     std::to_string(parser.get().result_int()));
        }
    } else {
        stream.connect(resolver.resolve(target_host, target_port));
    }
}

}  // namespace

struct WsClient::Impl {
    net::io_context ioc;
    ssl::context ctx{ssl::context::tls_client};
    std::unique_ptr<websocket::stream<beast::ssl_stream<beast::tcp_stream>>> ws;
    beast::flat_buffer read_buf;
    int last_timeout_ms = -2;
    std::string host;

    Impl() {
        ctx.set_default_verify_paths();
        ctx.set_verify_mode(ssl::verify_peer);
        read_buf.reserve(64 * 1024);
    }
};

WsClient::WsClient() : impl_(new Impl) {}

WsClient::~WsClient() {
    close();
    delete impl_;
}

void WsClient::connect(const std::string& url) { connect(url, 16 * 1024 * 1024); }

void WsClient::connect(const std::string& url, std::size_t max_message_bytes) {
    close();
    const ParsedUrl parsed = parse_url(url);
    if (!parsed.tls) throw std::runtime_error("websocket requires tls");
    impl_->ws = std::make_unique<websocket::stream<beast::ssl_stream<beast::tcp_stream>>>(impl_->ioc, impl_->ctx);
    auto& lowest = beast::get_lowest_layer(*impl_->ws);
    lowest.expires_after(std::chrono::seconds(10));
    connect_tcp_maybe_proxy(impl_->ioc, lowest, parsed.host, parsed.port);
    lowest.socket().set_option(tcp::no_delay(true));
    enable_quickack(lowest.socket().native_handle());
    if (!SSL_set_tlsext_host_name(impl_->ws->next_layer().native_handle(), parsed.host.c_str())) {
        throw std::runtime_error("sni failed");
    }
    impl_->ws->next_layer().set_verify_callback(ssl::host_name_verification(parsed.host));
    impl_->ws->next_layer().handshake(ssl::stream_base::client);
    lowest.expires_never();
    impl_->ws->read_message_max(max_message_bytes);
    impl_->host = parsed.host;
    if (parsed.port != "443") impl_->host += ":" + parsed.port;
    websocket::stream_base::timeout opt;
    opt.handshake_timeout = std::chrono::seconds(30);
    opt.idle_timeout = websocket::stream_base::none();
    opt.keep_alive_pings = false;
    impl_->ws->set_option(opt);
    impl_->last_timeout_ms = 0;
    impl_->ws->handshake(impl_->host, parsed.target);
}

void WsClient::send_text(std::string_view text) {
    if (!impl_->ws) throw std::runtime_error("websocket not connected");
    impl_->ws->text(true);
    impl_->ws->write(net::buffer(text.data(), text.size()));
}

bool WsClient::read_text(std::string& out, bool& timed_out, int timeout_ms) {
    timed_out = false;
    if (!impl_->ws) return false;
    if (timeout_ms != impl_->last_timeout_ms) {
        websocket::stream_base::timeout opt;
        opt.handshake_timeout = std::chrono::seconds(30);
        opt.idle_timeout = timeout_ms > 0 ? std::chrono::milliseconds(timeout_ms) : websocket::stream_base::none();
        opt.keep_alive_pings = false;
        impl_->ws->set_option(opt);
        impl_->last_timeout_ms = timeout_ms;
    }
    impl_->read_buf.clear();
    try {
        impl_->ws->read(impl_->read_buf);
    } catch (const beast::system_error& err) {
        if (err.code() == beast::error::timeout || err.code() == net::error::timed_out) {
            timed_out = true;
            return false;
        }
        throw;
    }
    enable_quickack(beast::get_lowest_layer(*impl_->ws).socket().native_handle());
    if (!impl_->ws->got_text() && !impl_->ws->got_binary()) return false;
    const auto data = impl_->read_buf.data();
    out.assign(static_cast<const char*>(data.data()), data.size());
    return true;
}

void WsClient::close() {
    if (!impl_ || !impl_->ws) return;
    beast::error_code ec;
    impl_->ws->close(websocket::close_code::normal, ec);
    impl_->ws.reset();
}

bool WsClient::is_open() const { return impl_ && impl_->ws != nullptr; }

int WsClient::native_fd() const {
    if (!is_open()) return -1;
    auto& lowest = beast::get_lowest_layer(*impl_->ws);
    if (!lowest.socket().is_open()) return -1;
    return lowest.socket().native_handle();
}

bool WsClient::tls_pending() const {
    if (!is_open()) return false;
    return SSL_pending(impl_->ws->next_layer().native_handle()) > 0;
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
        if (ws->tls_pending()) {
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
    std::unique_ptr<beast::ssl_stream<beast::tcp_stream>> stream;
    std::string host;
    std::string port;

    KeepAliveConn() {
        ctx.set_default_verify_paths();
        ctx.set_verify_mode(ssl::verify_peer);
    }

    void reset() {
        if (stream) {
            beast::error_code ec;
            beast::get_lowest_layer(*stream).socket().close(ec);
            stream.reset();
        }
        host.clear();
        port.clear();
    }

    void ensure(const std::string& h, const std::string& p) {
        if (stream && host == h && port == p && beast::get_lowest_layer(*stream).socket().is_open()) return;
        reset();
        auto s = std::make_unique<beast::ssl_stream<beast::tcp_stream>>(ioc, ctx);
        beast::get_lowest_layer(*s).expires_after(std::chrono::seconds(15));
        connect_tcp_maybe_proxy(ioc, beast::get_lowest_layer(*s), h, p);
        beast::get_lowest_layer(*s).socket().set_option(tcp::no_delay(true));
        enable_quickack(beast::get_lowest_layer(*s).socket().native_handle());
        if (!SSL_set_tlsext_host_name(s->native_handle(), h.c_str())) {
            throw std::runtime_error("sni failed");
        }
        s->set_verify_callback(ssl::host_name_verification(h));
        s->handshake(ssl::stream_base::client);
        stream = std::move(s);
        host = h;
        port = p;
    }
};

HttpResponse https_request(std::string_view method, const std::string& url,
                           const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body) {
    HttpResponse response;
    thread_local KeepAliveConn pool;
    try {
        const ParsedUrl parsed = parse_url(url);
        const bool idempotent = (method == "GET" || method == "HEAD");
        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool reused = (pool.stream && pool.host == parsed.host && pool.port == parsed.port);
            pool.ensure(parsed.host, parsed.port);
            beast::get_lowest_layer(*pool.stream).expires_after(std::chrono::seconds(15));

            http::request<http::string_body> req{http::string_to_verb(std::string(method)), parsed.target, 11};
            req.set(http::field::host, parsed.host);
            req.set(http::field::user_agent, "cex-mm");
            req.set(http::field::accept, "application/json");
            req.set(http::field::connection, "keep-alive");
            for (const auto& header : headers) req.set(header.first, header.second);
            if (!body.empty()) {
                req.body() = std::string(body);
                req.prepare_payload();
            }

            beast::error_code ec;
            http::write(*pool.stream, req, ec);
            if (ec) {
                pool.reset();
                // Retry once ONLY if the stale keep-alive connection broke on write (or GET).
                if (attempt == 0 && (reused || idempotent)) continue;
                response.error = ec.message();
                return response;
            }
            beast::flat_buffer buffer;
            http::response<http::string_body> res;
            http::read(*pool.stream, buffer, res, ec);
            if (ec) {
                pool.reset();
                // Never blindly retry a POST whose write already succeeded (avoid double-place).
                if (attempt == 0 && idempotent && reused) continue;
                response.error = ec.message();
                return response;
            }
            if (!res.keep_alive()) pool.reset();
            response.status = static_cast<int>(res.result_int());
            response.body = std::move(res.body());
            return response;
        }
    } catch (const std::exception& ex) {
        pool.reset();
        response.error = ex.what();
    }
    return response;
}

}  // namespace mm
