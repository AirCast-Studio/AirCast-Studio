#include "preview_server.h"

#include <obs-module.h>
#include <util/platform.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
static constexpr sock_t INVALID_SOCK = INVALID_SOCKET;
static void close_sock(sock_t s) { if (s != INVALID_SOCK) closesocket(s); }
static int send_flags() { return 0; }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using sock_t = int;
static constexpr sock_t INVALID_SOCK = -1;
static void close_sock(sock_t s) { if (s != INVALID_SOCK) close(s); }
static int send_flags()
{
#ifdef MSG_NOSIGNAL
	return MSG_NOSIGNAL;
#else
	return 0;
#endif
}
#endif

namespace aircast {

namespace {

constexpr uint32_t kMaxPreviewDim = 960;
constexpr uint32_t kMaxThumbDim = 320;
constexpr uint64_t kThumbMinIntervalNs = 100ULL * 1000ULL * 1000ULL; // 10 fps max for non-selected cards
constexpr uint8_t kFmtI420 = 1;
constexpr uint8_t kFlagFullRange = 1 << 0;
constexpr uint8_t kFlagBt709 = 1 << 1;

// ── Self-contained SHA-1 + Base64 for RFC 6455 Sec-WebSocket-Accept ──────────
std::array<uint8_t, 20> sha1(const std::string &input)
{
	auto rol = [](uint32_t v, unsigned bits) -> uint32_t { return (v << bits) | (v >> (32 - bits)); };
	uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;

	std::vector<uint8_t> msg(input.begin(), input.end());
	uint64_t bit_len = uint64_t(msg.size()) * 8;
	msg.push_back(0x80);
	while ((msg.size() % 64) != 56)
		msg.push_back(0);
	for (int i = 7; i >= 0; --i)
		msg.push_back(uint8_t((bit_len >> (i * 8)) & 0xFF));

	uint32_t w[80];
	for (size_t off = 0; off < msg.size(); off += 64) {
		for (int i = 0; i < 16; ++i) {
			w[i] = (uint32_t(msg[off + i * 4]) << 24) | (uint32_t(msg[off + i * 4 + 1]) << 16) |
			       (uint32_t(msg[off + i * 4 + 2]) << 8) | uint32_t(msg[off + i * 4 + 3]);
		}
		for (int i = 16; i < 80; ++i)
			w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

		uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
		for (int i = 0; i < 80; ++i) {
			uint32_t f, k;
			if (i < 20) {
				f = (b & c) | ((~b) & d);
				k = 0x5A827999u;
			} else if (i < 40) {
				f = b ^ c ^ d;
				k = 0x6ED9EBA1u;
			} else if (i < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8F1BBCDCu;
			} else {
				f = b ^ c ^ d;
				k = 0xCA62C1D6u;
			}
			uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol(b, 30);
			b = a;
			a = t;
		}
		h0 += a;
		h1 += b;
		h2 += c;
		h3 += d;
		h4 += e;
	}

	std::array<uint8_t, 20> out{};
	uint32_t hs[5] = {h0, h1, h2, h3, h4};
	for (int i = 0; i < 5; ++i) {
		out[i * 4 + 0] = uint8_t((hs[i] >> 24) & 0xFF);
		out[i * 4 + 1] = uint8_t((hs[i] >> 16) & 0xFF);
		out[i * 4 + 2] = uint8_t((hs[i] >> 8) & 0xFF);
		out[i * 4 + 3] = uint8_t(hs[i] & 0xFF);
	}
	return out;
}

std::string base64_encode(const uint8_t *data, size_t len)
{
	static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((len + 2) / 3) * 4);
	for (size_t i = 0; i < len; i += 3) {
		uint32_t n = uint32_t(data[i]) << 16;
		if (i + 1 < len) n |= uint32_t(data[i + 1]) << 8;
		if (i + 2 < len) n |= uint32_t(data[i + 2]);
		out.push_back(kTab[(n >> 18) & 63]);
		out.push_back(kTab[(n >> 12) & 63]);
		out.push_back(i + 1 < len ? kTab[(n >> 6) & 63] : '=');
		out.push_back(i + 2 < len ? kTab[n & 63] : '=');
	}
	return out;
}

std::string random_hex(size_t bytes)
{
	static constexpr char kHex[] = "0123456789abcdef";
	std::random_device rd;
	std::string out;
	out.reserve(bytes * 2);
	for (size_t i = 0; i < bytes; ++i) {
		uint8_t b = uint8_t(rd() & 0xFF);
		out.push_back(kHex[b >> 4]);
		out.push_back(kHex[b & 0xF]);
	}
	return out;
}

// ── Binary frame header (16 bytes LE) ────────────────────────────────────────
void write_u16_le(uint8_t *p, uint16_t v)
{
	p[0] = uint8_t(v & 0xFF);
	p[1] = uint8_t((v >> 8) & 0xFF);
}

void write_u32_le(uint8_t *p, uint32_t v)
{
	p[0] = uint8_t(v & 0xFF);
	p[1] = uint8_t((v >> 8) & 0xFF);
	p[2] = uint8_t((v >> 16) & 0xFF);
	p[3] = uint8_t((v >> 24) & 0xFF);
}

void pack_header(uint8_t *hdr, uint32_t channel_id, uint16_t w, uint16_t h, uint8_t flags, uint32_t seq)
{
	write_u32_le(hdr + 0, channel_id);
	write_u16_le(hdr + 4, w);
	write_u16_le(hdr + 6, h);
	hdr[8] = kFmtI420;
	hdr[9] = flags;
	write_u16_le(hdr + 10, 0);
	write_u32_le(hdr + 12, seq);
}

void copy_plane(uint8_t *dst, const uint8_t *src, uint32_t stride, uint32_t w, uint32_t h)
{
	for (uint32_t y = 0; y < h; ++y)
		std::memcpy(dst + size_t(y) * w, src + size_t(y) * stride, w);
}

void scale_plane(uint8_t *dst, const uint8_t *src, uint32_t stride, uint32_t src_w, uint32_t src_h, uint32_t out_w,
                 uint32_t out_h)
{
	if (out_w == src_w && out_h == src_h) {
		copy_plane(dst, src, stride, out_w, out_h);
		return;
	}
	if (out_w * 2 <= src_w && out_h * 2 <= src_h && src_w == out_w * 2 && src_h == out_h * 2) {
		for (uint32_t y = 0; y < out_h; ++y) {
			const uint8_t *r0 = src + size_t(y * 2) * stride;
			const uint8_t *r1 = r0 + stride;
			uint8_t *o = dst + size_t(y) * out_w;
			for (uint32_t x = 0; x < out_w; ++x) {
				uint32_t sx = x * 2;
				o[x] = uint8_t((uint32_t(r0[sx]) + r0[sx + 1] + r1[sx] + r1[sx + 1] + 2u) >> 2);
			}
		}
		return;
	}
	for (uint32_t y = 0; y < out_h; ++y) {
		uint32_t sy = uint32_t((uint64_t(y) * src_h) / out_h);
		const uint8_t *row = src + size_t(sy) * stride;
		uint8_t *o = dst + size_t(y) * out_w;
		for (uint32_t x = 0; x < out_w; ++x) {
			uint32_t sx = uint32_t((uint64_t(x) * src_w) / out_w);
			o[x] = row[sx];
		}
	}
}

void scale_nv12_uv(uint8_t *dst_u, uint8_t *dst_v, const uint8_t *src_uv, uint32_t stride, uint32_t src_cw,
                   uint32_t src_ch, uint32_t out_cw, uint32_t out_ch)
{
	if (out_cw == src_cw && out_ch == src_ch) {
		for (uint32_t y = 0; y < out_ch; ++y) {
			const uint8_t *row = src_uv + size_t(y) * stride;
			uint8_t *ou = dst_u + size_t(y) * out_cw;
			uint8_t *ov = dst_v + size_t(y) * out_cw;
			for (uint32_t x = 0; x < out_cw; ++x) {
				ou[x] = row[x * 2];
				ov[x] = row[x * 2 + 1];
			}
		}
		return;
	}
	for (uint32_t y = 0; y < out_ch; ++y) {
		uint32_t sy = uint32_t((uint64_t(y) * src_ch) / out_ch);
		const uint8_t *row = src_uv + size_t(sy) * stride;
		uint8_t *ou = dst_u + size_t(y) * out_cw;
		uint8_t *ov = dst_v + size_t(y) * out_cw;
		for (uint32_t x = 0; x < out_cw; ++x) {
			uint32_t sx = uint32_t((uint64_t(x) * src_cw) / out_cw);
			ou[x] = row[sx * 2];
			ov[x] = row[sx * 2 + 1];
		}
	}
}

// ── Server state ─────────────────────────────────────────────────────────────
std::mutex g_srv_mtx;
sock_t g_listen_sock = INVALID_SOCK;
uint16_t g_port = 0;
std::string g_token;
std::thread g_accept_thread;
std::thread g_send_thread;
std::atomic<bool> g_running{false};
std::atomic<bool> g_client_connected{false};

std::mutex g_client_mtx;
sock_t g_client_sock = INVALID_SOCK;

std::mutex g_q_mtx;
std::condition_variable g_q_cv;
std::map<uint32_t, std::vector<uint8_t>> g_pending; // latest frame per channel_id
std::atomic<uint32_t> g_seq{1};

std::atomic<int> g_selected_camera{0};
std::mutex g_thumb_mtx;
std::map<uint32_t, uint64_t> g_last_thumb_ns;

// Program raw video callback state
// g_prog_mtx is held while adding/removing the callback, which waits for libobs's video thread; the callback runs
// on that thread, so it must never take g_prog_mtx (it deadlocked the whole engine). It reads g_prog_size instead.
std::mutex g_prog_mtx;
bool g_prog_active = false;
std::atomic<uint32_t> g_prog_size{0}; // w << 16 | h, set only while the callback is not registered

bool send_all(sock_t s, const uint8_t *buf, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		auto n = send(s, reinterpret_cast<const char *>(buf + sent),
#ifdef _WIN32
		              int(len - sent),
#else
		              len - sent,
#endif
		              send_flags());
		if (n <= 0)
			return false;
		sent += size_t(n);
	}
	return true;
}

bool send_ws_frame(sock_t s, uint8_t opcode, const uint8_t *payload, size_t len)
{
	uint8_t hdr[10];
	size_t hlen = 0;
	hdr[0] = uint8_t(0x80 | (opcode & 0x0F));
	if (len < 126) {
		hdr[1] = uint8_t(len);
		hlen = 2;
	} else if (len <= 0xFFFF) {
		hdr[1] = 126;
		hdr[2] = uint8_t((len >> 8) & 0xFF);
		hdr[3] = uint8_t(len & 0xFF);
		hlen = 4;
	} else {
		hdr[1] = 127;
		for (int i = 0; i < 8; ++i)
			hdr[2 + i] = uint8_t((uint64_t(len) >> ((7 - i) * 8)) & 0xFF);
		hlen = 10;
	}
	return send_all(s, hdr, hlen) && (len == 0 || send_all(s, payload, len));
}

void drop_client(sock_t expected)
{
	std::lock_guard l(g_client_mtx);
	if (expected == INVALID_SOCK || g_client_sock == expected) {
		if (g_client_sock != INVALID_SOCK) {
			shutdown(g_client_sock,
#ifdef _WIN32
			         SD_BOTH
#else
			         SHUT_RDWR
#endif
			);
			close_sock(g_client_sock);
			g_client_sock = INVALID_SOCK;
		}
		g_client_connected.store(false, std::memory_order_release);
	}
}

void set_sock_timeouts(sock_t s, int ms)
{
#ifdef _WIN32
	DWORD tv = DWORD(ms);
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#else
	timeval tv{ms / 1000, (ms % 1000) * 1000};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

bool is_allowed_origin(std::string origin)
{
	if (origin.empty())
		return true;
	for (char &c : origin)
		c = char(std::tolower(static_cast<unsigned char>(c)));
	if (origin == "null" || origin == "file://" || origin.rfind("file://", 0) == 0)
		return true;
	for (const std::string_view prefix :
	     {"http://127.0.0.1", "https://127.0.0.1", "http://localhost", "https://localhost"}) {
		if (origin.rfind(prefix, 0) == 0) {
			if (origin.size() == prefix.size() || origin[prefix.size()] == ':' || origin[prefix.size()] == '/')
				return true;
		}
	}
	return false;
}

bool do_ws_handshake(sock_t s, const std::string &expected_token)
{
	set_sock_timeouts(s, 2000);
	std::string req;
	req.reserve(1024);
	char buf[512];
	while (req.find("\r\n\r\n") == std::string::npos && req.size() < 4096) {
		auto n = recv(s, buf, sizeof(buf), 0);
		if (n <= 0)
			return false;
		req.append(buf, size_t(n));
	}

	auto first_eol = req.find("\r\n");
	if (first_eol == std::string::npos)
		return false;
	std::string req_line = req.substr(0, first_eol);
	std::string needle = "token=" + expected_token;
	auto tok_pos = req_line.find(needle);
	size_t after_tok = tok_pos == std::string::npos ? 0 : tok_pos + needle.size();
	if (tok_pos == std::string::npos ||
	    (after_tok < req_line.size() && req_line[after_tok] != ' ' && req_line[after_tok] != '&')) {
		static constexpr char k403[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all(s, reinterpret_cast<const uint8_t *>(k403), sizeof(k403) - 1);
		return false;
	}

	// Parse Sec-WebSocket-Key and Origin (case-insensitive header names)
	std::string ws_key;
	std::string origin;
	size_t pos = first_eol + 2;
	while (pos < req.size()) {
		auto eol = req.find("\r\n", pos);
		if (eol == std::string::npos || eol == pos)
			break;
		std::string line = req.substr(pos, eol - pos);
		pos = eol + 2;
		auto colon = line.find(':');
		if (colon == std::string::npos)
			continue;
		std::string name = line.substr(0, colon);
		for (char &c : name)
			c = char(std::tolower(static_cast<unsigned char>(c)));
		auto trim_val = [&](size_t start) {
			std::string val = line.substr(start);
			while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
				val.erase(val.begin());
			while (!val.empty() && (val.back() == ' ' || val.back() == '\t'))
				val.pop_back();
			return val;
		};
		if (name == "sec-websocket-key")
			ws_key = trim_val(colon + 1);
		else if (name == "origin")
			origin = trim_val(colon + 1);
	}
	if (!is_allowed_origin(origin)) {
		static constexpr char k403[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all(s, reinterpret_cast<const uint8_t *>(k403), sizeof(k403) - 1);
		return false;
	}
	if (ws_key.empty())
		return false;

	auto digest = sha1(ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
	std::string accept = base64_encode(digest.data(), digest.size());
	std::string resp =
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
	if (!send_all(s, reinterpret_cast<const uint8_t *>(resp.data()), resp.size()))
		return false;

	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
	int sndbuf = 2 * 1024 * 1024;
	setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
	return true;
}

int poll_socket_readable(sock_t s)
{
#ifdef _WIN32
	fd_set rfds, efds;
	FD_ZERO(&rfds);
	FD_ZERO(&efds);
	FD_SET(s, &rfds);
	FD_SET(s, &efds);
	timeval tv{0, 0};
	int rc = select(0, &rfds, nullptr, &efds, &tv);
	if (rc < 0 || (rc > 0 && FD_ISSET(s, &efds)))
		return -1;
	return (rc > 0 && FD_ISSET(s, &rfds)) ? 1 : 0;
#else
	pollfd pfd{s, POLLIN, 0};
	int rc = poll(&pfd, 1, 0);
	if (rc < 0)
		return -1;
	if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
		return -1;
	return (rc > 0 && (pfd.revents & POLLIN)) ? 1 : 0;
#endif
}

bool recv_exact_bytes(sock_t s, uint8_t *buf, size_t len)
{
	size_t got = 0;
	while (got < len) {
		auto r = recv(s, reinterpret_cast<char *>(buf + got),
#ifdef _WIN32
		              int(len - got),
#else
		              len - got,
#endif
		              0);
		if (r <= 0)
			return false;
		got += size_t(r);
	}
	return true;
}

// Drain any incoming control frames (close/ping) without blocking. Returns false if closed.
bool check_client_alive(sock_t s)
{
	for (;;) {
		int st = poll_socket_readable(s);
		if (st < 0)
			return false;
		if (st == 0)
			break;
		uint8_t hdr[2];
#ifdef _WIN32
		u_long nb = 1;
		ioctlsocket(s, FIONBIO, &nb);
		int n = recv(s, reinterpret_cast<char *>(hdr), 2, 0);
		nb = 0;
		ioctlsocket(s, FIONBIO, &nb);
		if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
			break;
		if (n != 2)
			return false;
#else
		auto n = recv(s, hdr, 2, MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		if (n != 2)
			return false;
#endif
		uint8_t opcode = hdr[0] & 0x0F;
		bool masked = (hdr[1] & 0x80) != 0;
		uint64_t plen = hdr[1] & 0x7F;
		if (plen == 126) {
			uint8_t ext[2];
			if (!recv_exact_bytes(s, ext, 2))
				return false;
			plen = (uint64_t(ext[0]) << 8) | ext[1];
		} else if (plen == 127) {
			uint8_t ext[8];
			if (!recv_exact_bytes(s, ext, 8))
				return false;
			plen = 0;
			for (int i = 0; i < 8; ++i)
				plen = (plen << 8) | ext[i];
		}
		uint8_t mask[4] = {};
		if (masked && !recv_exact_bytes(s, mask, 4))
			return false;
		if (plen > 4096)
			return false;
		std::vector<uint8_t> body(static_cast<size_t>(plen));
		if (!body.empty() && !recv_exact_bytes(s, body.data(), body.size()))
			return false;
		if (masked)
			for (size_t i = 0; i < body.size(); ++i)
				body[i] ^= mask[i & 3];
		if (opcode == 0x8) // Close
			return false;
		if (opcode == 0x9) // Ping -> Pong
			if (!send_ws_frame(s, 0xA, body.data(), body.size()))
				return false;
	}
	return true;
}

void accept_loop()
{
	while (g_running.load(std::memory_order_acquire)) {
		sock_t ls = g_listen_sock;
		if (ls == INVALID_SOCK)
			break;
		sockaddr_in peer{};
		socklen_t plen = sizeof(peer);
		sock_t cs = accept(ls, reinterpret_cast<sockaddr *>(&peer), &plen);
		if (cs == INVALID_SOCK) {
			if (!g_running.load(std::memory_order_acquire))
				break;
			continue;
		}
		if (!do_ws_handshake(cs, g_token)) {
			close_sock(cs);
			continue;
		}
		// Replace any previous preview client (e.g. renderer reloaded)
		{
			std::lock_guard l(g_client_mtx);
			if (g_client_sock != INVALID_SOCK) {
				shutdown(g_client_sock,
#ifdef _WIN32
				         SD_BOTH
#else
				         SHUT_RDWR
#endif
				);
				close_sock(g_client_sock);
			}
			g_client_sock = cs;
			g_client_connected.store(true, std::memory_order_release);
		}
		g_q_cv.notify_one();
	}
}

void send_loop()
{
	std::map<uint32_t, std::vector<uint8_t>> batch;
	while (g_running.load(std::memory_order_acquire)) {
		{
			std::unique_lock l(g_q_mtx);
			g_q_cv.wait_for(l, std::chrono::milliseconds(100), [&] {
				return !g_running.load(std::memory_order_acquire) ||
				       (g_client_connected.load(std::memory_order_acquire) && !g_pending.empty());
			});
			if (!g_running.load(std::memory_order_acquire))
				break;
			batch.swap(g_pending);
		}

		sock_t cs = INVALID_SOCK;
		{
			std::lock_guard l(g_client_mtx);
			cs = g_client_sock;
		}
		if (cs == INVALID_SOCK) {
			batch.clear();
			continue;
		}

		if (!check_client_alive(cs)) {
			drop_client(cs);
			set_program_preview(false);
			batch.clear();
			continue;
		}

		for (auto &[ch, pkt] : batch) {
			(void)ch;
			if (!send_ws_frame(cs, 0x2, pkt.data(), pkt.size())) {
				drop_client(cs);
				set_program_preview(false);
				break;
			}
		}
		batch.clear();
	}
}

void raw_program_cb(void *, struct video_data *frame)
{
	if (!frame || !frame->data[0] || !g_client_connected.load(std::memory_order_relaxed))
		return;
	const uint32_t size = g_prog_size.load(std::memory_order_acquire);
	const uint32_t w = size >> 16, h = size & 0xFFFF;
	if (!w || !h)
		return;

	size_t y_bytes = size_t(w) * h;
	size_t uv_bytes = (size_t(w) / 2) * (size_t(h) / 2);
	std::vector<uint8_t> pkt(16 + y_bytes + uv_bytes * 2);
	pack_header(pkt.data(), 0, uint16_t(w), uint16_t(h), kFlagBt709, g_seq.fetch_add(1, std::memory_order_relaxed));

	uint8_t *dst = pkt.data() + 16;
	copy_plane(dst, frame->data[0], frame->linesize[0], w, h);
	copy_plane(dst + y_bytes, frame->data[1], frame->linesize[1], w / 2, h / 2);
	copy_plane(dst + y_bytes + uv_bytes, frame->data[2], frame->linesize[2], w / 2, h / 2);

	{
		std::lock_guard l(g_q_mtx);
		g_pending[0] = std::move(pkt);
	}
	g_q_cv.notify_one();
}

} // namespace

PreviewEndpoint start_preview_server()
{
	std::lock_guard l(g_srv_mtx);
	if (g_running.load(std::memory_order_acquire))
		return {g_port, g_token};

	sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
	if (ls == INVALID_SOCK) {
		blog(LOG_WARNING, "[aircast] preview server: socket() failed");
		return {};
	}
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(ls, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(ls, 4) != 0) {
		blog(LOG_WARNING, "[aircast] preview server: bind/listen failed");
		close_sock(ls);
		return {};
	}
	socklen_t alen = sizeof(addr);
	if (getsockname(ls, reinterpret_cast<sockaddr *>(&addr), &alen) != 0) {
		close_sock(ls);
		return {};
	}

	g_listen_sock = ls;
	g_port = ntohs(addr.sin_port);
	g_token = random_hex(16);
	g_running.store(true, std::memory_order_release);
	g_accept_thread = std::thread(accept_loop);
	g_send_thread = std::thread(send_loop);

	blog(LOG_INFO, "[aircast] live preview server listening on 127.0.0.1:%u", unsigned(g_port));
	return {g_port, g_token};
}

void stop_preview_server()
{
	set_program_preview(false);
	std::lock_guard l(g_srv_mtx);
	if (!g_running.exchange(false, std::memory_order_acq_rel))
		return;
	if (g_listen_sock != INVALID_SOCK) {
		shutdown(g_listen_sock,
#ifdef _WIN32
		         SD_BOTH
#else
		         SHUT_RDWR
#endif
		);
		close_sock(g_listen_sock);
		g_listen_sock = INVALID_SOCK;
	}
	drop_client(INVALID_SOCK);
	g_q_cv.notify_all();
	if (g_accept_thread.joinable())
		g_accept_thread.join();
	if (g_send_thread.joinable())
		g_send_thread.join();
	{
		std::lock_guard ql(g_q_mtx);
		g_pending.clear();
	}
	g_port = 0;
	g_token.clear();
}

ProgramPreviewState set_program_preview(bool enabled)
{
	std::lock_guard l(g_prog_mtx);
	if (!enabled) {
		if (g_prog_active) {
			obs_remove_raw_video_callback(raw_program_cb, nullptr);
			g_prog_active = false;
			g_prog_size.store(0, std::memory_order_release);
		}
		return {false, 0, 0};
	}

	obs_video_info ovi{};
	if (!obs_get_video_info(&ovi) || !ovi.base_width || !ovi.base_height)
		return {false, 0, 0};

	uint32_t w = ovi.base_width;
	uint32_t h = ovi.base_height;
	uint32_t max_side = std::max(w, h);
	if (max_side > kMaxPreviewDim) {
		double s = double(kMaxPreviewDim) / double(max_side);
		w = uint32_t(w * s);
		h = uint32_t(h * s);
	}
	w = std::max(2u, w & ~1u);
	h = std::max(2u, h & ~1u);

	const uint32_t size = w << 16 | h; // both at most kMaxPreviewDim
	if (g_prog_active && g_prog_size.load(std::memory_order_acquire) == size)
		return {true, w, h};
	if (g_prog_active) {
		obs_remove_raw_video_callback(raw_program_cb, nullptr);
		g_prog_active = false;
	}

	video_scale_info conv{};
	conv.format = VIDEO_FORMAT_I420;
	conv.width = w;
	conv.height = h;
	conv.range = VIDEO_RANGE_PARTIAL;
	conv.colorspace = VIDEO_CS_709;

	g_prog_size.store(size, std::memory_order_release);
	g_prog_active = true;
	obs_add_raw_video_callback(&conv, raw_program_cb, nullptr);
	return {true, w, h};
}

void set_selected_preview_camera(int camera_id)
{
	g_selected_camera.store(camera_id > 0 ? camera_id : 0, std::memory_order_release);
}

void push_camera_preview(int camera_id, const AVFrame *fr, bool face)
{
	if (camera_id <= 0 || !fr || !g_client_connected.load(std::memory_order_relaxed))
		return;
	const bool nv12 = fr->format == AV_PIX_FMT_NV12;
	const bool i420 = fr->format == AV_PIX_FMT_YUV420P || fr->format == AV_PIX_FMT_YUVJ420P;
	if (!nv12 && !i420)
		return;
	if (fr->width < 2 || fr->height < 2)
		return;

	const bool selected = (camera_id == g_selected_camera.load(std::memory_order_acquire));
	if (face && !selected)
		return;

	const uint32_t channel_id = face ? (uint32_t(camera_id) | 0x80000000u) : uint32_t(camera_id);
	if (!selected || face) {
		uint64_t now = os_gettime_ns();
		const uint64_t min_interval = face ? (33ULL * 1000ULL * 1000ULL) : kThumbMinIntervalNs;
		std::lock_guard tl(g_thumb_mtx);
		auto &last = g_last_thumb_ns[channel_id];
		if (last != 0 && now >= last && (now - last) < min_interval)
			return;
		last = now;
	}

	uint32_t src_w = uint32_t(fr->width) & ~1u;
	uint32_t src_h = uint32_t(fr->height) & ~1u;
	uint32_t max_dim = (selected && !face) ? kMaxPreviewDim : kMaxThumbDim;
	uint32_t out_w = src_w;
	uint32_t out_h = src_h;
	uint32_t max_side = std::max(src_w, src_h);
	if (max_side > max_dim) {
		double s = double(max_dim) / double(max_side);
		out_w = uint32_t(src_w * s);
		out_h = uint32_t(src_h * s);
	}
	out_w = std::max(2u, out_w & ~1u);
	out_h = std::max(2u, out_h & ~1u);

	bool full_range = fr->color_range == AVCOL_RANGE_JPEG || fr->format == AV_PIX_FMT_YUVJ420P;
	bool bt709 = fr->colorspace == AVCOL_SPC_BT709;
	uint8_t flags = (full_range ? kFlagFullRange : 0) | (bt709 ? kFlagBt709 : 0);

	size_t y_bytes = size_t(out_w) * out_h;
	size_t uv_bytes = (size_t(out_w) / 2) * (size_t(out_h) / 2);
	std::vector<uint8_t> pkt(16 + y_bytes + uv_bytes * 2);
	pack_header(pkt.data(), channel_id, uint16_t(out_w), uint16_t(out_h), flags,
	            g_seq.fetch_add(1, std::memory_order_relaxed));

	uint8_t *dst = pkt.data() + 16;
	scale_plane(dst, fr->data[0], uint32_t(fr->linesize[0]), src_w, src_h, out_w, out_h);
	if (nv12) {
		scale_nv12_uv(dst + y_bytes, dst + y_bytes + uv_bytes, fr->data[1], uint32_t(fr->linesize[1]), src_w / 2,
		              src_h / 2, out_w / 2, out_h / 2);
	} else {
		scale_plane(dst + y_bytes, fr->data[1], uint32_t(fr->linesize[1]), src_w / 2, src_h / 2, out_w / 2,
		            out_h / 2);
		scale_plane(dst + y_bytes + uv_bytes, fr->data[2], uint32_t(fr->linesize[2]), src_w / 2, src_h / 2,
		            out_w / 2, out_h / 2);
	}

	{
		std::lock_guard l(g_q_mtx);
		g_pending[channel_id] = std::move(pkt);
	}
	g_q_cv.notify_one();
}

} // namespace aircast
