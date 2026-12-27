// PLB http-server benchmark implemented with C++20 + Boost.Beast/Asio.
//
// Build (Boost headers are header-only for this example):
//   clang++ -std=c++20 -O3 -DNDEBUG -pthread -I/opt/homebrew/include \
//       bench/http_server_boost.cpp -o /tmp/http_boost
//
// All n client requests and server sessions run concurrently on one Asio
// io_context driven by up to 8 worker threads. Each connection is closed
// after one POST /api request, matching the other HTTP/1.1 implementations.
#include <boost/asio.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

static size_t parse_value(const std::string& body) {
  size_t p = body.find("\"value\"");
  if (p == std::string::npos) return 0;
  p = body.find(':', p);
  if (p == std::string::npos) return 0;
  ++p;
  while (p < body.size() && (body[p] < '0' || body[p] > '9')) ++p;
  size_t v = 0;
  while (p < body.size() && body[p] >= '0' && body[p] <= '9') {
    v = v * 10 + static_cast<size_t>(body[p] - '0');
    ++p;
  }
  return v;
}

class ServerSession : public std::enable_shared_from_this<ServerSession> {
 public:
  explicit ServerSession(tcp::socket socket) : stream_(std::move(socket)) {}
  void start() { do_read(); }

 private:
  void do_read() {
    auto self = shared_from_this();
    http::async_read(stream_, buffer_, req_,
        [self](beast::error_code ec, std::size_t) {
          if (ec) return self->close();
          self->handle_request();
        });
  }

  void handle_request() {
    size_t value = parse_value(req_.body());
    auto res = std::make_shared<http::response<http::string_body>>(
        http::status::ok, req_.version());
    res->set(http::field::content_type, "text/plain");
    res->keep_alive(false);
    res->body() = std::to_string(value);
    res->prepare_payload();
    auto self = shared_from_this();
    http::async_write(stream_, *res,
        [self, res](beast::error_code, std::size_t) { self->close(); });
  }

  void close() {
    beast::error_code ec;
    beast::get_lowest_layer(stream_).socket().shutdown(
        tcp::socket::shutdown_both, ec);
    beast::get_lowest_layer(stream_).close();
  }

  beast::tcp_stream stream_;
  beast::flat_buffer buffer_;
  http::request<http::string_body> req_;
};

class Listener : public std::enable_shared_from_this<Listener> {
 public:
  Listener(net::io_context& ioc, tcp::endpoint endpoint)
      : ioc_(ioc), acceptor_(ioc) {
    beast::error_code ec;
    acceptor_.open(endpoint.protocol(), ec);
    acceptor_.set_option(net::socket_base::reuse_address(true), ec);
    acceptor_.bind(endpoint, ec);
    acceptor_.listen(net::socket_base::max_listen_connections, ec);
    if (ec) throw std::runtime_error(ec.message());
  }

  void start() { do_accept(); }

 private:
  void do_accept() {
    auto self = shared_from_this();
    acceptor_.async_accept(
        [self](beast::error_code ec, tcp::socket socket) {
          if (!ec) std::make_shared<ServerSession>(std::move(socket))->start();
          if (!ec) self->do_accept();
        });
  }

  net::io_context& ioc_;
  tcp::acceptor acceptor_;
};

struct State {
  std::atomic<long long> sum{0};
  std::atomic<int> done{0};
  int n;
  std::mutex mutex;
  std::condition_variable cv;
  bool finished = false;

  explicit State(int n_) : n(n_) {}

  void add(size_t value) {
    sum.fetch_add(static_cast<long long>(value), std::memory_order_relaxed);
    if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == n) {
      std::lock_guard<std::mutex> lock(mutex);
      finished = true;
      cv.notify_one();
    }
  }
};

class ClientSession : public std::enable_shared_from_this<ClientSession> {
 public:
  ClientSession(net::io_context& ioc, unsigned short port, int value,
                std::shared_ptr<State> state)
      : stream_(ioc), port_(port), value_(value), state_(std::move(state)) {}

  void start() {
    stream_.expires_after(std::chrono::seconds(10));
    auto self = shared_from_this();
    stream_.async_connect(
        tcp::endpoint(net::ip::make_address_v4("127.0.0.1"), port_),
        [self](beast::error_code ec) {
          if (ec) return self->retry();
          self->do_write();
        });
  }

  http::request<http::string_body> req_{http::verb::post, "/api", 11};

 private:
  void do_write() {
    stream_.expires_after(std::chrono::seconds(10));
    auto self = shared_from_this();
    http::async_write(stream_, req_,
        [self](beast::error_code ec, std::size_t) {
          if (ec) return self->retry();
          self->do_read();
        });
  }

  void do_read() {
    stream_.expires_after(std::chrono::seconds(10));
    auto self = shared_from_this();
    http::async_read(stream_, buffer_, res_,
        [self](beast::error_code ec, std::size_t) {
          if (ec) return self->retry();
          size_t v = 0;
          for (char c : self->res_.body()) {
            if (c < '0' || c > '9') break;
            v = v * 10 + static_cast<size_t>(c - '0');
          }
          self->state_->add(v);
          beast::error_code ignore;
          beast::get_lowest_layer(self->stream_).socket().shutdown(
              tcp::socket::shutdown_both, ignore);
          beast::get_lowest_layer(self->stream_).close();
        });
  }

  void retry() {
    beast::error_code ignore;
    beast::get_lowest_layer(stream_).close();
    auto self = shared_from_this();
    auto timer = std::make_shared<net::steady_timer>(stream_.get_executor());
    timer->expires_after(std::chrono::milliseconds(1));
    timer->async_wait([self, timer](beast::error_code) {
      self->buffer_.consume(self->buffer_.size());
      self->res_ = {};
      self->start();
    });
  }

  beast::tcp_stream stream_;
  unsigned short port_;
  int value_;
  std::shared_ptr<State> state_;
  beast::flat_buffer buffer_;
  http::response<http::string_body> res_;
};

int main(int argc, char** argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 10;
  if (n <= 0) return 2;
  std::signal(SIGPIPE, SIG_IGN);
  net::io_context ioc;
  std::mt19937 rng(static_cast<unsigned>(
      std::chrono::steady_clock::now().time_since_epoch().count()));
  std::uniform_int_distribution<int> dist(30000, 40000);
  std::shared_ptr<Listener> listener;
  unsigned short port = 0;
  for (int attempt = 0; attempt < 100; ++attempt) {
    port = static_cast<unsigned short>(dist(rng));
    try {
      listener = std::make_shared<Listener>(
          ioc, tcp::endpoint(net::ip::make_address_v4("127.0.0.1"), port));
      break;
    } catch (...) {
      listener.reset();
    }
  }
  if (!listener) return 3;
  listener->start();

  auto state = std::make_shared<State>(n);
  for (int i = 1; i <= n; ++i) {
    auto client = std::make_shared<ClientSession>(ioc, port, i, state);
    client->req_.set(http::field::host, "localhost");
    client->req_.set(http::field::content_type, "application/json");
    client->req_.body() = "{\"value\":" + std::to_string(i) + "}";
    client->req_.prepare_payload();
    client->start();
  }

  unsigned workers = std::thread::hardware_concurrency();
  if (workers == 0) workers = 4;
  if (workers > 8) workers = 8;
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < workers; ++i) {
    threads.emplace_back([&ioc] { ioc.run(); });
  }
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->cv.wait(lock, [&state] { return state->finished; });
  }
  std::cout << state->sum.load() << std::endl;
  ioc.stop();
  for (auto& t : threads) t.join();
  return 0;
}
