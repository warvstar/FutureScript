// The host, serving HTTP and watching files (native build; all of it is the io effect):
//   httpListen(port)  httpListen({port, host})   -> the port it listens on (0: one free); host "127.0.0.1" unless given
//   httpAccept(port)  the next request: {id, method, url, path, query, headers, body} (waits); nil once closed
//   httpRespond(id, res)  its response, all of it: res a str or a u8s (200), or {status, headers, body}; -> false if the
//                     client has gone
//   httpRespondPart(id, res)  a part of it (the first: its status and headers too), sent at once, chunked: server-sent
//                     events, a long download; httpRespond(id, ...) ends it. -> false once the client has gone
//   httpClose(port)   stops listening (the port is free when it returns); its connections close, httpAccept
//                     returns nil
//   watchFiles(dir)   -> a watch: fileChanges(w) waits for files under dir to change, -> their paths (dir + "/...");
//                     changes 50 ms apart come together. unwatchFiles(w) stops it (fileChanges returns nil)
// `spawn httpAccept(port)` and `spawn fileChanges(w)` wait in the background (isolate.cpp), so a loop can waitAny on both.
//
// A thread accepts each server's connections, and each connection has a thread that reads its requests (one at a
// time: the next once the last is answered, HTTP/1.1 keep-alive) into the server's queue. httpAccept takes from
// the queue; httpRespond writes on the caller's thread. The program decides when to answer, so a slow request doesn't hold
// up the others: keep its id and answer later.
#include "wika.h"
#include <arpa/inet.h>
#include <cmath>
#include <condition_variable>
#include <fcntl.h>
#include <deque>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

struct FsWatch;
FsWatch* fsWatchStart(const std::string& dir, std::string& why);
bool fsWatchNext(FsWatch* w, std::vector<std::string>& out, const std::atomic<bool>* cancel);
void fsWatchWake(FsWatch* w);
void fsWatchStop(FsWatch* w);

namespace {
V str(std::string_view s) { return box(newStr(s)); }

constexpr size_t MAX_HEAD = 64 << 10, MAX_BODY = 1ull << 30;

struct Conn {
  int fd = -1;
  std::mutex mu;  // the fields below, and writes to fd
  std::condition_variable cv;
  bool answered = false;  // the request's response is complete: the reader goes on to the next
  bool dead = false;      // closed, or a write failed
  bool keep = true;       // keep-alive after this response
  bool head = false;      // a HEAD request: a response without its body
  bool http10 = false;
  bool started = false;   // httpRespondPart sent the status and headers
  bool chunked = false;
};
struct Request {
  double id = 0;
  std::string method, target, body;
  std::vector<std::pair<std::string, std::string>> headers;
};
struct Server {
  int fd = -1, port = 0, wake[2] = {-1, -1};  // wake: httpClose's word to the accepting thread
  std::mutex mu;
  std::condition_variable cv;
  std::deque<Request> queue;
  std::vector<std::weak_ptr<Conn>> conns;
  bool closed = false, listening = true;  // listening: until the accepting thread has closed fd
};
std::mutex mu;  // the two maps and nextId
auto& servers = *new std::unordered_map<int, std::shared_ptr<Server>>;      // by port
auto& waiting = *new std::unordered_map<double, std::shared_ptr<Conn>>;     // a request not yet answered: its connection
double nextId = 0;

bool writeAll(int fd, std::string_view s) {
  while (!s.empty()) {
    ssize_t k = send(fd, s.data(), s.size(), 0);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    s.remove_prefix((size_t)k);
  }
  return true;
}
const char* reason(int status) {
  switch (status) {
    case 100: return "Continue";
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 303: return "See Other";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Content";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "";
  }
}
std::string lower(std::string_view s) {
  std::string o(s);
  for (char& c : o) c = (char)tolower((unsigned char)c);
  return o;
}
std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}
const std::string* header(const Request& q, std::string_view name) {
  for (auto& [k, v] : q.headers) if (k == name) return &v;
  return nullptr;
}
bool hasToken(const std::string* v, std::string_view token) {  // "keep-alive, Upgrade" has "upgrade"
  if (!v) return false;
  std::string l = lower(*v);
  for (size_t at = 0; at <= l.size();) {
    size_t c = l.find(',', at);
    if (c == std::string::npos) c = l.size();
    if (trim(std::string_view(l).substr(at, c - at)) == token) return true;
    at = c + 1;
  }
  return false;
}

// Reads more of the connection into buf: false at its end (or an error).
bool more(int fd, std::string& buf) {
  char b[65536];
  for (;;) {
    ssize_t k = recv(fd, b, sizeof b, 0);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    return buf.append(b, (size_t)k), true;
  }
}
// The next request from buf (reading more as it needs). false: the connection ended, or the request was bad (status:
// the response to send it before closing, or 0 for none).
bool readRequest(Conn& c, std::string& buf, Request& q, int& status) {
  status = 0;
  size_t end;
  while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
    if (buf.size() > MAX_HEAD) return status = 431, false;
    if (!more(c.fd, buf)) return false;
  }
  if (end > MAX_HEAD) return status = 431, false;
  std::string_view head(buf.data(), end);
  size_t eol = head.find("\r\n");
  std::string_view line = head.substr(0, eol);
  size_t s1 = line.find(' '), s2 = line.rfind(' ');
  if (s1 == std::string_view::npos || s2 == s1) return status = 400, false;
  q.method = std::string(line.substr(0, s1)), q.target = std::string(line.substr(s1 + 1, s2 - s1 - 1));
  std::string_view version = line.substr(s2 + 1);
  if (version != "HTTP/1.1" && version != "HTTP/1.0") return status = 505, false;
  c.http10 = version == "HTTP/1.0";
  for (size_t at = eol == std::string_view::npos ? head.size() : eol + 2; at < head.size();) {
    size_t e = head.find("\r\n", at);
    if (e == std::string_view::npos) e = head.size();
    std::string_view h = head.substr(at, e - at);
    size_t colon = h.find(':');
    if (colon == std::string_view::npos || colon == 0) return status = 400, false;
    std::string name = lower(h.substr(0, colon));
    std::string_view value = trim(h.substr(colon + 1));
    bool merged = false;
    for (auto& [k, v] : q.headers) if (k == name) v += ", ", v += value, merged = true;  // a repeated header: joined
    if (!merged) q.headers.push_back({name, std::string(value)});
    at = e + 2;
  }
  buf.erase(0, end + 4);
  const std::string* conn = header(q, "connection");
  c.keep = c.http10 ? hasToken(conn, "keep-alive") : !hasToken(conn, "close");
  c.head = q.method == "HEAD";
  if (hasToken(header(q, "expect"), "100-continue") && !writeAll(c.fd, "HTTP/1.1 100 Continue\r\n\r\n")) return false;
  if (hasToken(header(q, "transfer-encoding"), "chunked")) {  // size in hex, CRLF, that many bytes, CRLF; 0 ends it
    for (;;) {
      size_t e;
      while ((e = buf.find("\r\n")) == std::string::npos)
        if (buf.size() > 1024 || !more(c.fd, buf)) return status = buf.size() > 1024 ? 400 : 0, false;
      char* stop;
      unsigned long long n = strtoull(buf.c_str(), &stop, 16);
      if (stop == buf.c_str() || q.body.size() + n > MAX_BODY) return status = n > MAX_BODY ? 413 : 400, false;
      buf.erase(0, e + 2);
      if (n == 0) {  // trailers, then an empty line
        while ((e = buf.find("\r\n")) != 0) {
          if (e == std::string::npos) {
            if (buf.size() > MAX_HEAD || !more(c.fd, buf)) return false;
            continue;
          }
          buf.erase(0, e + 2);
        }
        buf.erase(0, 2);
        break;
      }
      while (buf.size() < n + 2) if (!more(c.fd, buf)) return false;
      q.body.append(buf, 0, n), buf.erase(0, n + 2);
    }
  } else if (const std::string* len = header(q, "content-length")) {
    char* stop;
    unsigned long long n = strtoull(len->c_str(), &stop, 10);
    if (stop == len->c_str() || *stop) return status = 400, false;
    if (n > MAX_BODY) return status = 413, false;
    while (buf.size() < n) if (!more(c.fd, buf)) return false;
    q.body = buf.substr(0, n), buf.erase(0, n);
  }
  return true;
}

void closeConn(Conn& c) {  // (c.mu held)
  if (c.dead) return;
  c.dead = true, shutdown(c.fd, SHUT_RDWR), c.cv.notify_all();
}

// A connection's thread: its requests, one at a time, into the server's queue.
void serveConn(std::shared_ptr<Server> s, std::shared_ptr<Conn> c) {
  std::string buf;
  for (;;) {
    Request q;
    int status;
    bool ok = readRequest(*c, buf, q, status);
    std::unique_lock<std::mutex> l(c->mu);
    if (c->dead) break;
    if (!ok) {
      if (status) writeAll(c->fd, "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
      break;
    }
    c->answered = c->started = c->chunked = false;
    {
      std::lock_guard<std::mutex> g(mu);
      q.id = ++nextId, waiting[q.id] = c;
    }
    {
      std::lock_guard<std::mutex> sl(s->mu);
      if (s->closed) break;
      s->queue.push_back(std::move(q)), s->cv.notify_all();
    }
    c->cv.wait(l, [&] { return c->answered || c->dead; });
    if (c->dead || !c->keep) break;
  }
  std::lock_guard<std::mutex> l(c->mu);
  closeConn(*c), close(c->fd);
}

void acceptLoop(std::shared_ptr<Server> s) {
  for (;;) {
    pollfd p[2] = {{s->fd, POLLIN, 0}, {s->wake[0], POLLIN, 0}};
    if (poll(p, 2, -1) <= 0) continue;
    if (p[1].revents) break;
    int fd = accept(s->fd, nullptr, nullptr);
    if (fd < 0) continue;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    auto c = std::make_shared<Conn>();
    c->fd = fd;
    {
      std::lock_guard<std::mutex> l(s->mu);
      if (s->closed) {
        close(fd);
        break;
      }
      std::erase_if(s->conns, [](auto& w) { return w.expired(); });
      s->conns.push_back(c);
    }
    std::thread(serveConn, s, c).detach();
  }
  close(s->fd), close(s->wake[0]), close(s->wake[1]);
  std::lock_guard<std::mutex> l(s->mu);
  s->listening = false, s->cv.notify_all();
}

int portArg(V v, const char* fn) {
  if (!isNum(v) || num(v) != std::trunc(num(v)) || num(v) < 0 || num(v) > 65535)
    ERR("@argument %s() expects a port: a whole number 0 to 65535, got %s", fn, isNum(v) ? toStr(v).c_str() : typeName(v));
  return (int)num(v);
}
std::shared_ptr<Server> serverArg(V v, const char* fn) {
  int port = portArg(v, fn);
  std::shared_ptr<Server> s;
  {
    std::lock_guard<std::mutex> l(mu);  // (never ERR with a lock held: it unwinds without releasing it)
    if (auto it = servers.find(port); it != servers.end()) s = it->second;
  }
  if (!s) ERR("@argument %s(): nothing listens on port %d here (httpListen(port) first)", fn, port);
  return s;
}
bool listening(int port) {  // this program listens on port (a server not closed)
  std::shared_ptr<Server> s;
  {
    std::lock_guard<std::mutex> l(mu);
    if (auto it = servers.find(port); it != servers.end()) s = it->second;
  }
  if (!s) return false;
  std::lock_guard<std::mutex> l(s->mu);
  return !s->closed;
}

V n_listen(V opts) {
  std::string host = "127.0.0.1";
  int port = 0;
  if (isNum(opts)) port = portArg(opts, "httpListen");
  else if (is(opts, K::Map)) {
    for (auto& [k, x] : as<Map>(opts)->e) {
      std::string_view key = strViewArg(k, "httpListen", "an option name");
      if (key == "port") port = portArg(x, "httpListen");
      else if (key == "host") host = std::string(strViewArg(x, "httpListen", "host"));
      else ERR("@argument httpListen(): unknown option '%s' (port, host)", std::string(key).c_str());
    }
  } else ERR("@argument httpListen() expects a port or {port, host}, got %s", typeName(opts));
  if (port && listening(port)) ERR("@host httpListen(): this program already listens on port %d", port);
  addrinfo hints{}, *ai = nullptr;
  hints.ai_family = AF_UNSPEC, hints.ai_socktype = SOCK_STREAM, hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  std::string service = std::to_string(port);
  if (int e = getaddrinfo(host.c_str(), service.c_str(), &hints, &ai)) ERR("@host httpListen(): no such host %s: %s", host.c_str(), gai_strerror(e));
  int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol), one = 1;
  std::string why;
  if (fd < 0) why = strerror(errno);
  else {
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (bind(fd, ai->ai_addr, ai->ai_addrlen) || ::listen(fd, 128)) why = strerror(errno), close(fd);
  }
  freeaddrinfo(ai);
  if (!why.empty()) ERR("@host httpListen(): could not listen on %s port %d: %s", host.c_str(), port, why.c_str());
  sockaddr_storage a{};
  socklen_t n = sizeof a;
  getsockname(fd, (sockaddr*)&a, &n);
  port = ntohs(a.ss_family == AF_INET6 ? ((sockaddr_in6*)&a)->sin6_port : ((sockaddr_in*)&a)->sin_port);
  auto s = std::make_shared<Server>();
  s->fd = fd, s->port = port;
  if (pipe(s->wake)) {
    close(fd);
    ERR("@host httpListen(): no pipe: %s", strerror(errno));
  }
  for (int f : s->wake) fcntl(f, F_SETFD, FD_CLOEXEC);
  {
    std::lock_guard<std::mutex> l(mu);
    servers[port] = s;  // (a closed one stays, so httpAccept returns nil, until another listens on its port)
  }
  std::thread(acceptLoop, s).detach();
  return box((double)port);
}

// The next request (waiting for one): false once the server is closed, or when cancelled.
bool nextRequest(Server& s, Request& q, const std::atomic<bool>* cancel) {
  std::unique_lock<std::mutex> l(s.mu);
  for (;;) {
    if (!s.queue.empty()) return q = std::move(s.queue.front()), s.queue.pop_front(), true;
    if (s.closed || (cancel && cancel->load())) return false;
    if (cancel) s.cv.wait_for(l, std::chrono::milliseconds(100));
    else s.cv.wait(l);
  }
}
int hexDigit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
std::string decode(std::string_view s, bool plus) {  // %xx escapes (and, in a query, + as a space)
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    int a, b;
    if (s[i] == '%' && i + 2 < s.size() + 0 && (a = hexDigit(s[i + 1])) >= 0 && (b = hexDigit(s[i + 2])) >= 0) o += (char)(a * 16 + b), i += 2;
    else o += plus && s[i] == '+' ? ' ' : s[i];
  }
  return o;
}
V requestOf(bool got, const Request& q) {
  if (!got) return NIL;
  Map* m = make<Map>();
  volatile V keep = box(m);
  (void)keep;
  std::string_view t = q.target;
  size_t qm = t.find('?');
  std::string_view path = t.substr(0, qm), query = qm == std::string_view::npos ? std::string_view() : t.substr(qm + 1);
  if (size_t h = query.find('#'); h != std::string_view::npos) query = query.substr(0, h);
  mapPut(m, "id", box(q.id)), mapPut(m, "method", str(q.method)), mapPut(m, "url", str(q.target));
  mapPut(m, "path", str(decode(path, false)));
  Map* qs = make<Map>();
  mapPut(m, "query", box(qs));
  for (size_t at = 0; at < query.size();) {
    size_t amp = query.find('&', at);
    if (amp == std::string_view::npos) amp = query.size();
    std::string_view kv = query.substr(at, amp - at);
    size_t eq = kv.find('=');
    if (!kv.empty()) mapPut(qs, decode(kv.substr(0, eq), true), str(eq == std::string_view::npos ? "" : decode(kv.substr(eq + 1), true)));
    at = amp + 1;
  }
  Map* hs = make<Map>();
  mapPut(m, "headers", box(hs));
  for (auto& [k, v] : q.headers) mapPut(hs, k, str(v));
  mapPut(m, "body", str(q.body));
  return box(m);
}
V n_accept(V port) {
  auto s = serverArg(port, "httpAccept");
  Request q;
  bool got = nextRequest(*s, q, nullptr);
  return requestOf(got, q);
}

struct Response {
  int status = 200;
  bool hasStatus = false;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
};
Response responseArg(V res, const char* fn) {
  Response r;
  if (is(res, K::Map)) {
    for (auto& [k, x] : as<Map>(res)->e) {
      std::string_view key = strViewArg(k, fn, "an option name");
      if (key == "status") {
        if (!isNum(x) || num(x) < 100 || num(x) > 999 || num(x) != std::trunc(num(x))) ERR("@argument %s(): status must be a whole number 100 to 999, got %s", fn, toStr(x).c_str());
        r.status = (int)num(x), r.hasStatus = true;
      } else if (key == "body") {
        if (x != NIL) r.body = std::string(bytesViewArg(x, fn, "body"));
      } else if (key == "headers") {
        if (!is(x, K::Map)) ERR("@argument %s(): headers must be a map of strings", fn);
        for (auto& [hk, hv] : as<Map>(x)->e) {
          std::string name(strViewArg(hk, fn, "a header name")), value(strViewArg(hv, fn, "a header value"));
          if (name.find_first_of("\r\n:") != std::string::npos || value.find_first_of("\r\n") != std::string::npos)
            ERR("@argument %s(): a header can't have a line break (or a name a colon): %s", fn, name.c_str());
          r.headers.push_back({lower(name), value});
        }
      } else ERR("@argument %s(): unknown option '%s' (status, headers, body)", fn, std::string(key).c_str());
    }
  } else if (res != NIL) r.body = std::string(bytesViewArg(res, fn, "the response (a str or a u8s, or {status, headers, body})"));
  return r;
}
std::shared_ptr<Conn> connOf(V id, const char* fn) {
  if (!isNum(id)) ERR("@argument %s() expects a request's id (httpAccept(port).id), got %s", fn, typeName(id));
  std::shared_ptr<Conn> c;
  {
    std::lock_guard<std::mutex> l(mu);
    if (auto it = waiting.find(num(id)); it != waiting.end()) c = it->second;
  }
  if (!c) ERR("@argument %s(): no request %s waits for an answer (answered already?)", fn, toStr(id).c_str());
  return c;
}
bool answer(V id, V res, bool done, const char* fn) {
  Response r = responseArg(res, fn);
  auto c = connOf(id, fn);
  bool started;
  {
    std::lock_guard<std::mutex> l(c->mu);
    started = c->started;
  }
  if (started && r.hasStatus) ERR("@argument %s(): the status went with the first part (httpRespondPart)", fn);
  if (done) {
    std::lock_guard<std::mutex> l(mu);
    waiting.erase(num(id));
  }
  std::lock_guard<std::mutex> l(c->mu);
  if (c->dead) {
    if (done) c->answered = true, c->cv.notify_all();
    return false;
  }
  std::string out;
  if (!c->started) {
    bool given[3] = {false, false, false};  // content-type, content-length, transfer-encoding
    out = (c->http10 ? "HTTP/1.0 " : "HTTP/1.1 ") + std::to_string(r.status) + " " + reason(r.status) + "\r\n";
    for (auto& [k, v] : r.headers) {
      given[0] |= k == "content-type", given[1] |= k == "content-length", given[2] |= k == "transfer-encoding";
      if (k != "connection") out += k + ": " + v + "\r\n";
      else if (hasToken(&v, "close")) c->keep = false;
    }
    if (!given[0] && r.status != 204 && r.status != 304) out += "content-type: text/plain; charset=utf-8\r\n";
    if (done) {
      if (!given[1] && r.status != 204 && r.status != 304) out += "content-length: " + std::to_string(r.body.size()) + "\r\n";
    } else if (c->http10 || given[1]) c->keep = false;  // a part, then more, to the end of the connection
    else if (!given[2]) out += "transfer-encoding: chunked\r\n", c->chunked = true;
    if (!c->keep) out += "connection: close\r\n";
    else if (c->http10) out += "connection: keep-alive\r\n";
    out += "\r\n", c->started = true;
    if (done) {
      if (!c->head && r.status != 204 && r.status != 304) out += r.body;
      r.body.clear();
    }
  }
  if (c->head) r.body.clear();
  if (c->chunked) {
    if (!r.body.empty()) {
      char n[32];
      snprintf(n, sizeof n, "%zx\r\n", r.body.size());
      out += n, out += r.body, out += "\r\n";
    }
    if (done) out += "0\r\n\r\n";
  } else out += r.body;
  bool ok = writeAll(c->fd, out);
  if (!ok) closeConn(*c);
  if (done) c->answered = true, c->cv.notify_all();
  return ok;
}
V n_respond(V id, V res) { return boxb(answer(id, res, true, "httpRespond")); }
V n_respondPart(V id, V res) { return boxb(answer(id, res, false, "httpRespondPart")); }
V n_closeServer(V port) {
  auto s = serverArg(port, "httpClose");
  std::unique_lock<std::mutex> l(s->mu);
  if (s->closed) return NIL;
  s->closed = true, s->cv.notify_all();
  (void)!write(s->wake[1], "x", 1);
  s->cv.wait(l, [&] { return !s->listening; });  // the port is free once this returns
  for (auto& w : s->conns)
    if (auto c = w.lock()) {
      std::lock_guard<std::mutex> cl(c->mu);
      closeConn(*c);
    }
  return NIL;
}

// ---- watching files ----
std::mutex watchMu;
auto& watches = *new std::unordered_map<double, FsWatch*>;
double nextWatch = 0;
V n_watchFiles(V dir) {
  std::string d(strViewArg(dir, "watchFiles", "the directory")), why;
  FsWatch* w = fsWatchStart(d, why);
  if (!w) ERR("@host watchFiles(): can't watch %s: %s", d.c_str(), why.c_str());
  std::lock_guard<std::mutex> l(watchMu);
  watches[++nextWatch] = w;
  return box(nextWatch);
}
FsWatch* watchArg(V v, const char* fn) {
  FsWatch* w = nullptr;
  if (isNum(v)) {
    std::lock_guard<std::mutex> l(watchMu);
    if (auto it = watches.find(num(v)); it != watches.end()) w = it->second;
  }
  if (!w) ERR("@argument %s() expects a watch (watchFiles(dir)), got %s", fn, toStr(v).c_str());
  return w;
}
V changesOf(bool got, const std::vector<std::string>& paths) {
  if (!got) return NIL;
  List* l = make<List>();
  volatile V keep = box(l);
  (void)keep;
  for (auto& p : paths) { V s = str(p); l->v().push_back(s); }
  return box(l);
}
V n_fileChanges(V w) {
  std::vector<std::string> paths;
  bool got = fsWatchNext(watchArg(w, "fileChanges"), paths, nullptr);
  return changesOf(got, paths);
}
V n_unwatchFiles(V w) {
  fsWatchStop(watchArg(w, "unwatchFiles"));
  return NIL;
}

struct AcceptJob : BgJob {
  std::shared_ptr<Server> s;
  Request q;
  bool got = false;
  void work() override { got = nextRequest(*s, q, &cancel); }
  void stop() override { std::lock_guard<std::mutex> l(s->mu); s->cv.notify_all(); }
  V result() override { return requestOf(got, q); }
};
struct ChangesJob : BgJob {
  FsWatch* w = nullptr;
  std::vector<std::string> paths;
  bool got = false;
  void work() override { got = fsWatchNext(w, paths, &cancel); }
  void stop() override { fsWatchWake(w); }
  V result() override { return changesOf(got, paths); }
};
}  // namespace

BgJob* serveJob(const std::string& name, const V* args) {
  if (name == "httpAccept") { auto j = new AcceptJob; j->s = serverArg(args[0], "httpAccept"); return j; }
  if (name == "fileChanges") { auto j = new ChangesJob; j->w = watchArg(args[0], "fileChanges"); return j; }
  return nullptr;
}

void serveInit() {
  native<n_listen>("httpListen"), native<n_accept>("httpAccept"), native<n_respond>("httpRespond"), native<n_respondPart>("httpRespondPart");
  native<n_closeServer>("httpClose"), native<n_watchFiles>("watchFiles"), native<n_fileChanges>("fileChanges");
  native<n_unwatchFiles>("unwatchFiles");
}
