#include "platform/jdwp.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace gfx {
namespace {
constexpr uint8_t kVirtualMachine = 1, kReferenceType = 2, kClassType = 3, kObjectReference = 9, kEventRequest = 15, kEvent = 64;
constexpr uint8_t kVersion = 1, kClassesBySignature = 2, kAllClasses = 3, kAllThreads = 4, kIdSizes = 7, kSuspendVm = 8,
                  kResumeVm = 9, kCreateString = 11, kMethods = 5, kInvokeStatic = 3, kInvokeMethod = 6,
                  kEventSet = 1, kEventClear = 2, kEventClearAll = 3, kCompositeEvent = 100;
constexpr uint8_t kTagObject = 'L', kTagString = 's', kTagVoid = 'V', kEventBreakpoint = 2, kModKindLocationOnly = 7,
                  kTypeClass = 1, kSuspendAll = 2, kInvokeSingleThreaded = 1;

bool ObjectTag(uint8_t tag) {
    return tag == kTagObject || tag == kTagString || tag == 't' || tag == 'c' || tag == 'a' || tag == 'l' || tag == 'F';
}
uint32_t BigU32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void PutU16(std::vector<uint8_t>& out, uint16_t value) { out.push_back(uint8_t(value >> 8)); out.push_back(uint8_t(value)); }
void PutU32(std::vector<uint8_t>& out, uint32_t value) { out.push_back(uint8_t(value >> 24)); out.push_back(uint8_t(value >> 16)); out.push_back(uint8_t(value >> 8)); out.push_back(uint8_t(value)); }

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kBadSocket = INVALID_SOCKET;
int WouldBlock() { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAETIMEDOUT; }
void CloseSocket(Socket s) { if (s != kBadSocket) closesocket(s); }
#else
using Socket = int;
constexpr Socket kBadSocket = -1;
int WouldBlock() { return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS || errno == ETIMEDOUT; }
void CloseSocket(Socket s) { if (s != kBadSocket) close(s); }
#endif

class TcpJdwpChannel final : public JdwpChannel {
public:
    TcpJdwpChannel() {
#ifdef _WIN32
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw JdwpError("jdwp_unavailable", "Winsock initialization failed");
        wsa_ = true;
#endif
    }
    ~TcpJdwpChannel() override {
        Close();
#ifdef _WIN32
        if (wsa_) WSACleanup();
#endif
    }
    bool Connect(const std::string& host, uint16_t port, std::chrono::milliseconds timeout, const std::atomic_bool* cancel) override {
        Close();
        addrinfo hints{}, *result = nullptr;
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM; hints.ai_protocol = IPPROTO_TCP;
        const auto service = std::to_string(port);
        if (getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0 || !result)
            throw JdwpError("jdwp_unavailable", "Cannot resolve JDWP host " + host);
        socket_ = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
        if (socket_ == kBadSocket) { freeaddrinfo(result); throw JdwpError("jdwp_unavailable", "Cannot create JDWP socket"); }
        SetBlocking(false);
        int rc = connect(socket_, result->ai_addr, static_cast<int>(result->ai_addrlen));
        freeaddrinfo(result);
        if (rc != 0) {
            const bool pending = WouldBlock();
            if (!pending) { Close(); throw JdwpError("jdwp_unavailable", "JDWP forward refused the connection"); }
            fd_set writes; FD_ZERO(&writes); FD_SET(socket_, &writes);
            timeval wait{0, 20000};
            auto deadline = std::chrono::steady_clock::now() + timeout;
            bool ready = false;
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancel && cancel->load()) { Close(); throw JdwpError("cancelled", "JDWP connection cancelled"); }
                FD_ZERO(&writes); FD_SET(socket_, &writes);
                const auto selected = select(static_cast<int>(socket_ + 1), nullptr, &writes, nullptr, &wait);
                if (selected > 0) { ready = true; break; }
                if (selected < 0) { Close(); throw JdwpError("jdwp_unavailable", "JDWP connection select failed"); }
            }
            if (!ready) { Close(); throw JdwpError("timeout", "JDWP connection timed out"); }
            int error = 0; socklen_t size = sizeof(error);
            getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size);
            if (error) { Close(); throw JdwpError("jdwp_unavailable", "JDWP forward connection failed"); }
        }
        SetBlocking(true);
        SetIoTimeout(200);
        return true;
    }
    bool Send(const void* bytes, size_t length, const std::atomic_bool* cancel) override {
        const auto* data = static_cast<const char*>(bytes);
        size_t sent = 0;
        while (sent < length) {
            if (cancel && cancel->load()) throw JdwpError("cancelled", "JDWP send cancelled");
#ifdef _WIN32
            int n = ::send(socket_, data + sent, static_cast<int>(std::min<size_t>(length - sent, 8192)), 0);
#else
            ssize_t n = ::send(socket_, data + sent, std::min<size_t>(length - sent, 8192), MSG_NOSIGNAL);
#endif
            if (n > 0) { sent += static_cast<size_t>(n); continue; }
            if (WouldBlock()) continue;
            throw JdwpError("jdwp_unavailable", "JDWP connection closed during send");
        }
        return true;
    }
    size_t Receive(void* bytes, size_t capacity, std::chrono::milliseconds timeout, const std::atomic_bool* cancel) override {
        const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds(1));
        for (;;) {
            if (cancel && cancel->load()) throw JdwpError("cancelled", "JDWP receive cancelled");
            fd_set reads; FD_ZERO(&reads); FD_SET(socket_, &reads);
            timeval wait{0, 20000};
            const auto selected = select(static_cast<int>(socket_ + 1), &reads, nullptr, nullptr, &wait);
            if (selected < 0) return 0;
            if (selected == 0) {
                if (std::chrono::steady_clock::now() >= deadline) return 0;
                continue;
            }
#ifdef _WIN32
            int n = ::recv(socket_, static_cast<char*>(bytes), static_cast<int>(capacity), 0);
#else
            ssize_t n = ::recv(socket_, static_cast<char*>(bytes), capacity, 0);
#endif
            if (n > 0) return static_cast<size_t>(n);
            if (n == 0) { eof_ = true; return 0; }
            if (!WouldBlock() || std::chrono::steady_clock::now() >= deadline) return 0;
        }
    }
    void Close() override { if (socket_ != kBadSocket) { CloseSocket(socket_); socket_ = kBadSocket; eof_ = false; } }
    bool Eof() const { return eof_; }
private:
    void SetBlocking(bool blocking) {
#ifdef _WIN32
        u_long mode = blocking ? 0 : 1; ioctlsocket(socket_, FIONBIO, &mode);
#else
        int flags = fcntl(socket_, F_GETFL, 0); if (flags >= 0) fcntl(socket_, F_SETFL, blocking ? flags & ~O_NONBLOCK : flags | O_NONBLOCK);
#endif
    }
    void SetIoTimeout(long milliseconds) {
#ifdef _WIN32
        DWORD value = milliseconds; setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
        setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
#else
        timeval value{milliseconds / 1000, static_cast<suseconds_t>((milliseconds % 1000) * 1000)};
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
        setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value));
#endif
    }
    Socket socket_ = kBadSocket;
    bool eof_ = false;
#ifdef _WIN32
    bool wsa_ = false;
#endif
};
} // namespace

std::vector<uint8_t> EncodeJdwpPacket(uint32_t id, uint8_t flags, uint8_t commandSet, uint8_t command,
                                      const std::vector<uint8_t>& data) {
    std::vector<uint8_t> out; out.reserve(11 + data.size());
    PutU32(out, static_cast<uint32_t>(11 + data.size())); PutU32(out, id);
    out.push_back(flags); out.push_back(commandSet); out.push_back(command);
    out.insert(out.end(), data.begin(), data.end()); return out;
}
JdwpPacket DecodeJdwpPacket(const uint8_t* bytes, size_t length) {
    if (length < 11) throw JdwpError("jdwp_unavailable", "JDWP packet is shorter than its header");
    const auto size = BigU32(bytes);
    if (size != length || size < 11) throw JdwpError("jdwp_unavailable", "JDWP packet header rejected");
    JdwpPacket packet;
    packet.id = BigU32(bytes + 4); packet.flags = bytes[8];
    packet.command = uint16_t(uint16_t(bytes[9]) << 8 | bytes[10]);
    packet.data.assign(bytes + 11, bytes + length);
    return packet;
}
void JdwpFramer::Feed(const void* bytes, size_t length, std::vector<JdwpPacket>& output) {
    const auto* p = static_cast<const uint8_t*>(bytes);
    buffer_.insert(buffer_.end(), p, p + length);
    while (buffer_.size() >= 11) {
        const auto size = BigU32(buffer_.data());
        if (size < 11 || size > kMaxPacket) {
            buffer_.clear();
            throw JdwpError("jdwp_unavailable", "JDWP packet header rejected");
        }
        if (buffer_.size() < size) break;
        output.push_back(DecodeJdwpPacket(buffer_.data(), size));
        buffer_.erase(buffer_.begin(), buffer_.begin() + size);
    }
}
void JdwpFramer::Feed(const std::vector<uint8_t>& bytes, std::vector<JdwpPacket>& output) { Feed(bytes.data(), bytes.size(), output); }
std::unique_ptr<JdwpChannel> MakeTcpJdwpChannel() { return std::make_unique<TcpJdwpChannel>(); }

void AppendU8(std::vector<uint8_t>& out, uint8_t value) { out.push_back(value); }
void AppendU16(std::vector<uint8_t>& out, uint16_t value) { PutU16(out, value); }
void AppendU32(std::vector<uint8_t>& out, uint32_t value) { PutU32(out, value); }
void AppendU64(std::vector<uint8_t>& out, uint64_t value) { AppendU32(out, uint32_t(value >> 32)); AppendU32(out, uint32_t(value)); }
void AppendId(std::vector<uint8_t>& out, uint64_t value, uint32_t size) {
    if (size <= 4) AppendU32(out, uint32_t(value)); else AppendU64(out, value);
}
void AppendString(std::vector<uint8_t>& out, const std::string& value) {
    AppendU32(out, static_cast<uint32_t>(value.size())); out.insert(out.end(), value.begin(), value.end());
}
void RequireOffset(const std::vector<uint8_t>& data, size_t offset, size_t bytes) {
    if (offset > data.size() || data.size() - offset < bytes) throw JdwpError("jdwp_unavailable", "Truncated JDWP reply");
}
uint8_t ReadU8(const std::vector<uint8_t>& data, size_t& offset) { RequireOffset(data, offset, 1); return data[offset++]; }
uint16_t ReadU16(const std::vector<uint8_t>& data, size_t& offset) { RequireOffset(data, offset, 2); const auto value = uint16_t(uint16_t(data[offset]) << 8 | data[offset + 1]); offset += 2; return value; }
uint32_t ReadU32(const std::vector<uint8_t>& data, size_t& offset) { RequireOffset(data, offset, 4); const auto value = BigU32(data.data() + offset); offset += 4; return value; }
uint64_t ReadU64(const std::vector<uint8_t>& data, size_t& offset) { const auto high=ReadU32(data,offset);const auto low=ReadU32(data,offset);return (uint64_t(high)<<32)|low; }
uint64_t ReadId(const std::vector<uint8_t>& data, size_t& offset, uint32_t size) { return size <= 4 ? ReadU32(data, offset) : ReadU64(data, offset); }
std::string ReadString(const std::vector<uint8_t>& data, size_t& offset) {
    const auto length = ReadU32(data, offset); RequireOffset(data, offset, length);
    std::string value(reinterpret_cast<const char*>(data.data() + offset), length); offset += length; return value;
}

JdwpClient::JdwpClient(std::unique_ptr<JdwpChannel> channel, const std::atomic_bool* cancel, std::chrono::milliseconds timeout)
    : channel_(channel ? std::move(channel) : MakeTcpJdwpChannel()), cancel_(cancel), timeout_(timeout) {}
JdwpClient::~JdwpClient() { Close(); }
void JdwpClient::CheckCancelled() { if (cancel_ && cancel_->load()) throw JdwpError("cancelled", "JDWP operation cancelled"); }
void JdwpClient::AppendDiagnostic(const std::string& text) { diagnostics_ += (diagnostics_.empty() ? "" : "\n") + text; }
void JdwpClient::Connect(const std::string& host, uint16_t port) {
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    std::exception_ptr lastError;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = now < deadline
            ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            : std::chrono::milliseconds(0);
        channel_->Connect(host, port, std::max(remaining, std::chrono::milliseconds(500)), cancel_);
        try {
            Handshake();
            connected_ = true;
            return;
        } catch (...) {
            lastError = std::current_exception();
            channel_->Close();
            if (cancel_ && cancel_->load()) std::rethrow_exception(lastError);
            const auto* tcp = dynamic_cast<const TcpJdwpChannel*>(channel_.get());
            if (!tcp || std::chrono::steady_clock::now() >= deadline) std::rethrow_exception(lastError);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}
void JdwpClient::Close() { if (connected_) { try { ClearAllEvents(); } catch (...) {} channel_->Close(); connected_ = false; } }
void JdwpClient::Handshake() {
    static constexpr char kHandshake[] = "JDWP-Handshake";
    std::vector<uint8_t> reply(sizeof(kHandshake) - 1);
    channel_->Send(kHandshake, reply.size(), cancel_);
    size_t received = 0;
    const auto* tcp = dynamic_cast<const TcpJdwpChannel*>(channel_.get());
    const auto window = tcp ? std::min(timeout_, std::chrono::milliseconds(500)) : timeout_;
    const auto deadline = std::chrono::steady_clock::now() + window;
    while (received < reply.size() && std::chrono::steady_clock::now() < deadline) {
        CheckCancelled();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        const auto slice = std::min(std::max(remaining, std::chrono::milliseconds(1)), std::chrono::milliseconds(250));
        const auto n = channel_->Receive(reply.data() + received, reply.size() - received, slice, cancel_);
        if (n) received += n;
        else if (tcp && tcp->Eof()) break;
    }
    if (received != reply.size() || std::memcmp(reply.data(), kHandshake, reply.size()) != 0)
        throw JdwpError("jdwp_unavailable", "JDWP handshake failed; close other debuggers and retry a free port (received " + std::to_string(received) + " bytes)");
}
void JdwpClient::Queue(const JdwpPacket& packet) {
    if (packet.Reply()) replies_.emplace_back(packet.id, packet);
    else if (packet.flags == 0 && packet.command == (uint16_t(kEvent) << 8 | kCompositeEvent)) events_.push_back(packet);
}
std::vector<JdwpPacket> JdwpClient::ReadAvailable(std::chrono::milliseconds timeout) {
    std::vector<JdwpPacket> output;
    std::vector<uint8_t> bytes(8192);
    const auto n = channel_->Receive(bytes.data(), bytes.size(), timeout, cancel_);
    if (!n) {
        if (cancel_ && cancel_->load()) throw JdwpError("cancelled", "JDWP operation cancelled");
        const auto* tcp=dynamic_cast<const TcpJdwpChannel*>(channel_.get());if(tcp&&tcp->Eof())throw JdwpError("device_disconnected","JDWP connection closed");
        return output;
    }
    bytes.resize(n); framer_.Feed(bytes, output);
    for (const auto& packet : output) Queue(packet);
    return output;
}
std::vector<uint8_t> JdwpClient::ReadReply(uint32_t id) {
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    while (std::chrono::steady_clock::now() < deadline) {
        CheckCancelled();
        for (auto it = replies_.begin(); it != replies_.end(); ++it) if (it->first == id) {
            auto packet = std::move(it->second); replies_.erase(it);
            if (packet.command) throw JdwpError("jdwp_unavailable", "JDWP command failed with error " + std::to_string(packet.command));
            return packet.data;
        }
        ReadAvailable(std::chrono::milliseconds(100));
    }
    throw JdwpError("timeout", "Timed out waiting for a JDWP reply");
}
std::vector<uint8_t> JdwpClient::Command(uint8_t set, uint8_t command, const std::vector<uint8_t>& data) {
    const auto id = NextId();
    const auto packet = EncodeJdwpPacket(id, 0, set, command, data);
    channel_->Send(packet.data(), packet.size(), cancel_);
    return ReadReply(id);
}
std::string JdwpClient::Version() {
    const auto reply = Command(kVirtualMachine, kVersion); size_t offset = 0;
    const auto description = ReadString(reply, offset); ReadU32(reply, offset); ReadU32(reply, offset);
    const auto vmVersion = ReadString(reply, offset), vmName = ReadString(reply, offset);
    return description + " " + vmName + " " + vmVersion;
}
JdwpIds JdwpClient::IdSizes() {
    const auto reply = Command(kVirtualMachine, kIdSizes); size_t offset = 0;
    ids_.field = ReadU32(reply, offset); ids_.method = ReadU32(reply, offset); ids_.object = ReadU32(reply, offset);
    ids_.referenceType = ReadU32(reply, offset); ids_.frame = ReadU32(reply, offset);
    return ids_;
}
std::vector<JdwpClass> JdwpClient::ClassesBySignature(const std::string& signature) {
    std::vector<uint8_t> data; AppendString(data, signature);
    const auto reply = Command(kVirtualMachine, kClassesBySignature, data); size_t offset = 0;
    const auto count = ReadU32(reply, offset); std::vector<JdwpClass> result;
    for (uint32_t i = 0; i < count; ++i) {
        JdwpClass item; item.tag = ReadU8(reply, offset); item.refType = ReadId(reply, offset, ids_.referenceType);
        item.status = ReadU32(reply, offset); item.signature = signature; result.push_back(std::move(item));
    }
    return result;
}
std::vector<JdwpClass> JdwpClient::AllClasses() {
    const auto reply = Command(kVirtualMachine, kAllClasses); size_t offset = 0;
    const auto count = ReadU32(reply, offset); std::vector<JdwpClass> result;
    for (uint32_t i = 0; i < count; ++i) {
        JdwpClass item; item.tag = ReadU8(reply, offset); item.refType = ReadId(reply, offset, ids_.referenceType);
        item.signature = ReadString(reply, offset); item.status = ReadU32(reply, offset); result.push_back(std::move(item));
    }
    return result;
}
std::vector<JdwpMethod> JdwpClient::Methods(uint64_t refType) {
    std::vector<uint8_t> data; AppendId(data, refType, ids_.referenceType);
    const auto reply = Command(kReferenceType, kMethods, data); size_t offset = 0;
    const auto count = ReadU32(reply, offset); std::vector<JdwpMethod> result;
    for (uint32_t i = 0; i < count; ++i) {
        JdwpMethod item; item.id = ReadId(reply, offset, ids_.method); item.name = ReadString(reply, offset);
        item.signature = ReadString(reply, offset); item.modBits = ReadU32(reply, offset); result.push_back(std::move(item));
    }
    return result;
}
uint64_t JdwpClient::CreateString(const std::string& text) {
    std::vector<uint8_t> data; AppendString(data, text);
    const auto reply = Command(kVirtualMachine, kCreateString, data); size_t offset = 0;
    return ReadId(reply, offset, ids_.object);
}
JdwpInvokeReply JdwpClient::InvokeStatic(uint64_t classId, uint64_t thread, uint64_t methodId,
                                         const std::vector<JdwpValue>& arguments) {
    std::vector<uint8_t> data;
    AppendId(data, classId, ids_.referenceType); AppendId(data, thread, ids_.object); AppendId(data, methodId, ids_.method);
    AppendU32(data, static_cast<uint32_t>(arguments.size()));
    for (const auto& value : arguments) { AppendU8(data, value.tag); if (ObjectTag(value.tag)) AppendId(data, value.object, ids_.object); else if (value.tag == 'I' || value.tag == 'F') AppendU32(data, uint32_t(value.integer)); else if (value.tag == 'J' || value.tag == 'D') AppendU64(data, uint64_t(value.integer)); else if (value.tag != kTagVoid) AppendU8(data, uint8_t(value.integer)); }
    AppendU32(data, singleThreadedInvocations_?kInvokeSingleThreaded:0);
    const auto reply = Command(kClassType, kInvokeStatic, data); size_t offset = 0;
    JdwpInvokeReply result; result.result.tag = ReadU8(reply, offset);
    if (ObjectTag(result.result.tag)) result.result.object = ReadId(reply, offset, ids_.object);
    else if (result.result.tag == 'I' || result.result.tag == 'F') result.result.integer = ReadU32(reply, offset);
    else if (result.result.tag == 'J' || result.result.tag == 'D') result.result.integer = int64_t(ReadU64(reply, offset));
    const auto exceptionTag = ReadU8(reply, offset); const auto exception = ReadId(reply, offset, ids_.object);
    if (exceptionTag == kTagObject && exception) { result.exception = exception; throw JdwpError("native_initialization_failed", "Java Runtime.load() threw an exception; check agent diagnostics"); }
    return result;
}
JdwpInvokeReply JdwpClient::Invoke(uint64_t object, uint64_t thread, uint64_t classId, uint64_t methodId,
                                   const std::vector<JdwpValue>& arguments) {
    std::vector<uint8_t> data;
    AppendId(data, object, ids_.object); AppendId(data, thread, ids_.object);
    AppendId(data, classId, ids_.referenceType); AppendId(data, methodId, ids_.method);
    AppendU32(data, static_cast<uint32_t>(arguments.size()));
    for (const auto& value : arguments) { AppendU8(data, value.tag); if (ObjectTag(value.tag)) AppendId(data, value.object, ids_.object); else if (value.tag == 'I' || value.tag == 'F') AppendU32(data, uint32_t(value.integer)); else if (value.tag == 'J' || value.tag == 'D') AppendU64(data, uint64_t(value.integer)); else if (value.tag != kTagVoid) AppendU8(data, uint8_t(value.integer)); }
    AppendU32(data, singleThreadedInvocations_?kInvokeSingleThreaded:0);
    const auto reply = Command(kObjectReference, kInvokeMethod, data); size_t offset = 0;
    JdwpInvokeReply result; result.result.tag = ReadU8(reply, offset);
    if (ObjectTag(result.result.tag)) result.result.object = ReadId(reply, offset, ids_.object);
    else if (result.result.tag == 'I' || result.result.tag == 'F') result.result.integer = ReadU32(reply, offset);
    else if (result.result.tag == 'J' || result.result.tag == 'D') result.result.integer = int64_t(ReadU64(reply, offset));
    const auto exceptionTag = ReadU8(reply, offset); const auto exception = ReadId(reply, offset, ids_.object);
    if (exceptionTag == kTagObject && exception) { result.exception = exception; throw JdwpError("native_initialization_failed", "Java Runtime.load() threw an exception; check agent diagnostics"); }
    return result;
}
uint64_t JdwpClient::ReferenceType(uint64_t object) {
    std::vector<uint8_t> data; AppendId(data, object, ids_.object);
    const auto reply = Command(kObjectReference, 1, data); size_t offset = 0;
    ReadU8(reply, offset); // reference type tag
    return ReadId(reply, offset, ids_.referenceType);
}
uint64_t JdwpClient::NewInstance(uint64_t classId,uint64_t thread,uint64_t constructor,const std::vector<JdwpValue>& arguments){
    std::vector<uint8_t> data;AppendId(data,classId,ids_.referenceType);AppendId(data,thread,ids_.object);AppendId(data,constructor,ids_.method);AppendU32(data,uint32_t(arguments.size()));
    for(const auto& value:arguments){AppendU8(data,value.tag);if(ObjectTag(value.tag))AppendId(data,value.object,ids_.object);else if(value.tag=='I')AppendU32(data,uint32_t(value.integer));else if(value.tag=='J')AppendU64(data,uint64_t(value.integer));else throw JdwpError("jdwp_unavailable","Unsupported constructor argument type");}
    AppendU32(data,singleThreadedInvocations_?kInvokeSingleThreaded:0);const auto reply=Command(3,4,data);size_t offset=0;
    const auto tag=ReadU8(reply,offset);const auto object=ReadId(reply,offset,ids_.object);ReadU8(reply,offset);const auto exception=ReadId(reply,offset,ids_.object);
    if(exception||!ObjectTag(tag)||!object)throw JdwpError("app_file_unavailable","Java object construction failed while reading application shader files");return object;
}
uint32_t JdwpClient::SetBreakpoint(uint64_t classId, uint64_t methodId) {
    std::vector<uint8_t> data;
    AppendU8(data, kEventBreakpoint); AppendU8(data, kSuspendAll); AppendU32(data, 1); AppendU8(data, kModKindLocationOnly);
    AppendU8(data, kTypeClass); AppendId(data, classId, ids_.referenceType); AppendId(data, methodId, ids_.method); AppendU64(data, 0);
    const auto reply = Command(kEventRequest, kEventSet, data); size_t offset = 0; return ReadU32(reply, offset);
}
void JdwpClient::ClearEvent(uint8_t eventKind, uint32_t requestId) {
    std::vector<uint8_t> data; AppendU8(data, eventKind); AppendU32(data, requestId); Command(kEventRequest, kEventClear, data);
}
void JdwpClient::ClearAllEvents() { Command(kEventRequest, kEventClearAll); }
void JdwpClient::ResumeVm() { Command(kVirtualMachine, kResumeVm); }
void JdwpClient::SuspendVm() { Command(kVirtualMachine, kSuspendVm); }
JdwpBreakpointEvent JdwpClient::WaitForBreakpoint(uint32_t requestId, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        CheckCancelled();
        for (auto it = events_.begin(); it != events_.end();) {
            const auto& data = it->data;
            if (data.size() > 10 + ids_.object && data[5] == kEventBreakpoint) {
                size_t offset = 6; const auto id = ReadU32(data, offset);
                if (id == requestId) { const auto thread = ReadId(data, offset, ids_.object); it = events_.erase(it); return {id, thread}; }
            }
            ++it;
        }
        ReadAvailable(std::chrono::milliseconds(100));
    }
    throw JdwpError("timeout", "Timed out waiting for a JDWP lifecycle breakpoint");
}

std::vector<JdwpBreakpointSpec> DefaultGlesBreakpoints(bool allowResumeFallback) {
    std::vector<JdwpBreakpointSpec> result{{"Landroid/app/Application;", "onCreate", "()V", "Application.onCreate"}};
    if (allowResumeFallback) result.push_back({"Landroid/app/Activity;", "onResume", "()V", "Activity.onResume"});
    return result;
}
JdwpInjectResult InjectJdwpLibrary(JdwpClient& client, const JdwpInjectOptions& options) {
    JdwpInjectResult result;
    try {
        client.AppendDiagnostic(client.Version());
        client.IdSizes();
        const auto runtimeClasses = client.ClassesBySignature("Ljava/lang/Runtime;");
        if (runtimeClasses.empty()) throw JdwpError("jdwp_unavailable", "java.lang.Runtime was not loaded");
        const auto runtime = runtimeClasses.front(); const auto methods = client.Methods(runtime.refType);
        const auto getRuntime = std::find_if(methods.begin(), methods.end(), [](const JdwpMethod& m) { return m.name == "getRuntime"; });
        const auto load = std::find_if(methods.begin(), methods.end(), [](const JdwpMethod& m) { return m.name == "load"; });
        if (getRuntime == methods.end() || load == methods.end()) throw JdwpError("jdwp_unavailable", "Runtime.getRuntime/load methods were not found");
        bool reached = false; uint64_t thread = 0; uint32_t request = 0;
        for (const auto& spec : options.breakpoints) {
            auto classes = client.ClassesBySignature(spec.classSignature);
            if (classes.empty()) { client.AppendDiagnostic("missing breakpoint class " + spec.classSignature); continue; }
            const auto classMethods = client.Methods(classes.front().refType);
            const auto method = std::find_if(classMethods.begin(), classMethods.end(), [&](const JdwpMethod& m) {
                return m.name == spec.methodName && (spec.methodSignature.empty() || m.signature == spec.methodSignature); });
            if (method == classMethods.end()) { client.AppendDiagnostic("missing breakpoint method " + spec.label); continue; }
            request = client.SetBreakpoint(classes.front().refType, method->id);
            client.ResumeVm();
            try {
                const auto event = client.WaitForBreakpoint(request, options.breakpointTimeout);
                reached = true; thread = event.thread; result.breakpoint = spec.label; result.thread = thread;
                if (options.progress) options.progress("JDWP breakpoint reached at " + spec.label);
                break;
            } catch (const JdwpError& error) {
                client.AppendDiagnostic(spec.label + ": " + error.what());
                try { client.ClearEvent(kEventBreakpoint, request); } catch (...) {}
            }
        }
        if (!reached) throw JdwpError("jdwp_unavailable", "No supported early lifecycle breakpoint was reached");
        if(options.beforeLoad){client.ClearEvent(kEventBreakpoint,request);options.beforeLoad(client,thread);}
        if(!options.libraryPath.empty()){
            const auto pathObject = client.CreateString(options.libraryPath);
            const auto runtimeObject = client.InvokeStatic(runtime.refType, thread, getRuntime->id, {}).result.object;
            const auto runtimeType = client.ReferenceType(runtimeObject);
            client.AppendDiagnostic("Runtime.load invoked; a stale dlerror is not treated as initialization success");
            client.Invoke(runtimeObject, thread, runtimeType, load->id, {JdwpValue{kTagObject, pathObject, 0}});
            result.loaded = true;
        }else if(!options.beforeLoad)throw JdwpError("jdwp_unavailable","No debugger action was specified");
        try { client.ClearEvent(kEventBreakpoint, request); } catch (...) {}
        client.ResumeVm(); result.resumed = true;
        client.Close();
    } catch (...) {
        try { client.ResumeVm(); } catch (...) {}
        try { client.Close(); } catch (...) {}
        throw;
    }
    result.diagnostics = client.Diagnostics();
    return result;
}
} // namespace gfx
