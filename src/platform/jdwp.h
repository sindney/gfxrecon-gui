#pragma once
// Bounded native JDWP client used only to load the autonomous Android GLES agent.
// The wire codec is independent of sockets so it can be tested with fragmented packets.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfx {
class JdwpError : public std::runtime_error {
public:
    std::string code;
    JdwpError(std::string errorCode, const std::string& message)
        : std::runtime_error(message), code(std::move(errorCode)) {}
};

struct JdwpPacket {
    uint32_t id = 0;
    uint8_t flags = 0;
    uint16_t command = 0; // command-set/command for requests; error code for replies
    std::vector<uint8_t> data;
    bool Reply() const { return (flags & 0x80) != 0; }
};

// Accepts arbitrary byte fragments, enforces packet bounds, and emits complete packets.
class JdwpFramer {
public:
    static constexpr uint32_t kMaxPacket = 64u * 1024u * 1024u;
    void Feed(const void* bytes, size_t length, std::vector<JdwpPacket>& output);
    void Feed(const std::vector<uint8_t>& bytes, std::vector<JdwpPacket>& output);
    size_t Pending() const { return buffer_.size(); }
private:
    std::vector<uint8_t> buffer_;
};

std::vector<uint8_t> EncodeJdwpPacket(uint32_t id, uint8_t flags, uint8_t commandSet, uint8_t command,
                                      const std::vector<uint8_t>& data = {});
JdwpPacket DecodeJdwpPacket(const uint8_t* bytes, size_t length);
void AppendU8(std::vector<uint8_t>& out, uint8_t value);
void AppendU16(std::vector<uint8_t>& out, uint16_t value);
void AppendU32(std::vector<uint8_t>& out, uint32_t value);
void AppendU64(std::vector<uint8_t>& out, uint64_t value);
void AppendId(std::vector<uint8_t>& out, uint64_t value, uint32_t size);
void AppendString(std::vector<uint8_t>& out, const std::string& value);
uint8_t ReadU8(const std::vector<uint8_t>& data, size_t& offset);
uint16_t ReadU16(const std::vector<uint8_t>& data, size_t& offset);
uint32_t ReadU32(const std::vector<uint8_t>& data, size_t& offset);
uint64_t ReadU64(const std::vector<uint8_t>& data, size_t& offset);
uint64_t ReadId(const std::vector<uint8_t>& data, size_t& offset, uint32_t size);
std::string ReadString(const std::vector<uint8_t>& data, size_t& offset);
void RequireOffset(const std::vector<uint8_t>& data, size_t offset, size_t bytes);

// Bidirectional, cancellable byte channel. Tests provide an in-memory implementation.
class JdwpChannel {
public:
    virtual ~JdwpChannel() = default;
    virtual bool Connect(const std::string& host, uint16_t port, std::chrono::milliseconds timeout,
                         const std::atomic_bool* cancel) = 0;
    virtual bool Send(const void* bytes, size_t length, const std::atomic_bool* cancel) = 0;
    // Returns the number of bytes received, zero on timeout/cancel/clean close.
    virtual size_t Receive(void* bytes, size_t capacity, std::chrono::milliseconds timeout,
                           const std::atomic_bool* cancel) = 0;
    virtual void Close() = 0;
};
std::unique_ptr<JdwpChannel> MakeTcpJdwpChannel();

struct JdwpIds {
    uint32_t field = 4, method = 4, object = 8, referenceType = 8, frame = 8;
};
struct JdwpClass {
    uint8_t tag = 0;
    uint64_t refType = 0;
    std::string signature;
    uint32_t status = 0;
};
struct JdwpMethod {
    uint64_t id = 0;
    std::string name, signature;
    uint32_t modBits = 0;
};
struct JdwpValue {
    uint8_t tag = 0;
    uint64_t object = 0;
    int64_t integer = 0;
};
struct JdwpInvokeReply {
    JdwpValue result;
    uint64_t exception = 0;
};
struct JdwpBreakpointEvent {
    uint32_t requestId = 0;
    uint64_t thread = 0;
};

class JdwpClient {
public:
    JdwpClient(std::unique_ptr<JdwpChannel> channel, const std::atomic_bool* cancel = nullptr,
               std::chrono::milliseconds timeout = std::chrono::seconds(10));
    ~JdwpClient();
    JdwpClient(const JdwpClient&) = delete;
    JdwpClient& operator=(const JdwpClient&) = delete;

    void Connect(const std::string& host, uint16_t port);
    void Close();
    void Handshake();
    std::string Version();
    JdwpIds IdSizes();
    std::vector<JdwpClass> AllClasses();
    std::vector<JdwpClass> ClassesBySignature(const std::string& signature);
    std::vector<JdwpMethod> Methods(uint64_t refType);
    uint64_t ReferenceType(uint64_t object);
    uint64_t CreateString(const std::string& text);
    JdwpInvokeReply InvokeStatic(uint64_t classId, uint64_t thread, uint64_t methodId,
                                 const std::vector<JdwpValue>& arguments);
    JdwpInvokeReply Invoke(uint64_t object, uint64_t thread, uint64_t classId, uint64_t methodId,
                           const std::vector<JdwpValue>& arguments);
    uint64_t NewInstance(uint64_t classId,uint64_t thread,uint64_t constructor,const std::vector<JdwpValue>& arguments);
    uint32_t SetBreakpoint(uint64_t classId, uint64_t methodId);
    JdwpBreakpointEvent WaitForBreakpoint(uint32_t requestId, std::chrono::milliseconds timeout);
    void ClearEvent(uint8_t eventKind, uint32_t requestId);
    void ClearAllEvents();
    void ResumeVm();
    void SuspendVm();
    void SetSingleThreadedInvocations(bool enabled){singleThreadedInvocations_=enabled;}
    const JdwpIds& Ids() const { return ids_; }
    const std::string& Diagnostics() const { return diagnostics_; }
    void AppendDiagnostic(const std::string& text);
    // Raw command/reply used by wire-level tests and uncommon protocol extensions.
    std::vector<uint8_t> Command(uint8_t set, uint8_t command, const std::vector<uint8_t>& data = {});

private:
    std::vector<uint8_t> ReadReply(uint32_t id);
    std::vector<JdwpPacket> ReadAvailable(std::chrono::milliseconds timeout);
    void Queue(const JdwpPacket& packet);
    uint32_t NextId() { return nextId_ += 2; }
    void CheckCancelled();

    std::unique_ptr<JdwpChannel> channel_;
    const std::atomic_bool* cancel_;
    std::chrono::milliseconds timeout_;
    uint32_t nextId_ = 1;
    JdwpIds ids_;
    JdwpFramer framer_;
    std::vector<JdwpPacket> events_;
    std::vector<std::pair<uint32_t, JdwpPacket>> replies_;
    std::string diagnostics_;
    bool connected_ = false;
    // JDWP's default resumes event-suspended peers during invocation, avoiding
    // monitor/class-initialization deadlocks. SINGLE_THREADED is explicitly 0x01.
    bool singleThreadedInvocations_ = false;
};

struct JdwpBreakpointSpec {
    std::string classSignature;
    std::string methodName;
    std::string methodSignature; // empty: match by method name only
    std::string label;
};
struct JdwpInjectOptions {
    std::string libraryPath; // May be empty for a callback-only app inspection; loaded remains false.
    std::vector<JdwpBreakpointSpec> breakpoints;
    std::chrono::milliseconds breakpointTimeout{15000};
    std::function<void(const std::string&)> progress;
    // Optional finite work in the app's own context at the same early lifecycle
    // breakpoint, before its native engine or our capture agent initializes.
    std::function<void(JdwpClient&,uint64_t)> beforeLoad;
};
struct JdwpInjectResult {
    bool loaded = false;
    bool resumed = false;
    std::string breakpoint;
    uint64_t thread = 0;
    std::string diagnostics;
};
// Looks up Runtime, sets the first reachable lifecycle breakpoint, invokes Runtime.load(),
// checks the Java exception result, resumes the VM and closes the channel.
JdwpInjectResult InjectJdwpLibrary(JdwpClient& client, const JdwpInjectOptions& options);
// Returns the conventional early-lifecycle breakpoint and documented onResume fallback.
std::vector<JdwpBreakpointSpec> DefaultGlesBreakpoints(bool allowResumeFallback);
} // namespace gfx
