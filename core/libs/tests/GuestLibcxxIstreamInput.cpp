#include "prx/libc/include/LibcxxIstream.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

constexpr int GuestEof = -1;
constexpr std::uint32_t GoodBit = 0x0;
constexpr std::uint32_t BadBit = 0x1;
constexpr std::uint32_t EofBit = 0x2;
constexpr std::uint32_t FailBit = 0x4;
constexpr std::uint32_t SkipWs = 0x1000;

void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::abort();
    }
}

struct MockStreambuf;

struct MockStreambufVtable {
    std::uintptr_t reserved0[6]{};
    int (APS5_VABI* sync)(MockStreambuf*) = nullptr;
    std::uintptr_t showmanyc = 0;
    std::int64_t (APS5_VABI* xsgetn)(MockStreambuf*, char*, std::int64_t) = nullptr;
    int (APS5_VABI* underflow)(MockStreambuf*) = nullptr;
    int (APS5_VABI* uflow)(MockStreambuf*) = nullptr;
    int (APS5_VABI* pbackfail)(MockStreambuf*, int) = nullptr;
};

struct MockStreambuf {
    const MockStreambufVtable* vtable = nullptr;
    void* locale = nullptr;
    char* getStart = nullptr;
    char* getCurrent = nullptr;
    char* getEnd = nullptr;
    char* putStart = nullptr;
    char* putCurrent = nullptr;
    char* putEnd = nullptr;

    std::string source;
    std::size_t cursor = 0;
    int syncResult = 0;
    int syncCalls = 0;
    int underflowCalls = 0;
    int uflowCalls = 0;
    int xsgetnCalls = 0;
    int pbackfailCalls = 0;
    int lastPbackChar = -999;
    bool allowPbackfail = true;
    bool throwOnUnderflow = false;
    bool throwOnUflow = false;
    bool throwOnXsgetn = false;
    bool throwOnPbackfail = false;
    bool refillSingleChunk = true;
};

struct GuestIos {
    const void* vtable = nullptr;
    std::uint32_t fmtflags = SkipWs;
    std::uint32_t padding0 = 0;
    std::int64_t precision = 6;
    std::int64_t width = 0;
    std::uint32_t rdstate = GoodBit;
    std::uint32_t exceptions = GoodBit;
    MockStreambuf* rdbuf = nullptr;
    std::byte iosRest[0x58]{};
    void* tie = nullptr;
    int fill = ' ';
    std::uint32_t padding1 = 0;
};

struct VtableWithOffset {
    std::ptrdiff_t vbaseOffset = 0;
    std::uintptr_t offsetToTop = 0;
    const void* typeinfo = nullptr;
    std::uintptr_t dummyFn = 0;

    const void* AddressPoint() const {
        return &dummyFn;
    }
};

struct MockIstreamFixture {
    const void* vptr = nullptr;
    std::int64_t gcount = 123;
    std::uint64_t derivedGap = 0;
    GuestIos ios{};
    VtableWithOffset vtable{};

    explicit MockIstreamFixture(std::ptrdiff_t vbase = 24) {
        vtable.vbaseOffset = vbase;
        vptr = vtable.AddressPoint();
    }
};

struct MockBasicIstreamExact {
    const void* vptr = nullptr;
    std::int64_t gcount = 77;
    GuestIos ios{};
    VtableWithOffset vtable{};

    MockBasicIstreamExact() {
        vtable.vbaseOffset = sizeof(const void*) + sizeof(std::int64_t);
        vptr = vtable.AddressPoint();
    }
};

struct StreambufException : std::runtime_error {
    explicit StreambufException(const char* what) : std::runtime_error(what) {}
};

int APS5_VABI MockSync(MockStreambuf* sb) {
    ++sb->syncCalls;
    return sb->syncResult;
}

std::size_t CurrentPos(const MockStreambuf* sb) {
    if (sb->getCurrent != nullptr)
        return static_cast<std::size_t>(sb->getCurrent - sb->source.data());
    return sb->cursor;
}

int APS5_VABI MockUnderflow(MockStreambuf* sb) {
    ++sb->underflowCalls;
    if (sb->throwOnUnderflow)
        throw StreambufException("underflow fault");
    const std::size_t pos = CurrentPos(sb);
    sb->cursor = pos;
    if (pos >= sb->source.size())
        return GuestEof;
    const std::size_t chunk = sb->refillSingleChunk ? 1u : std::min<std::size_t>(4u, sb->source.size() - pos);
    sb->getStart = sb->source.data() + pos;
    sb->getCurrent = sb->getStart;
    sb->getEnd = sb->getStart + chunk;
    return static_cast<unsigned char>(*sb->getCurrent);
}

int APS5_VABI MockUflow(MockStreambuf* sb) {
    ++sb->uflowCalls;
    if (sb->throwOnUflow)
        throw StreambufException("uflow fault");
    std::size_t pos = CurrentPos(sb);
    if (pos >= sb->source.size()) {
        sb->cursor = pos;
        return GuestEof;
    }
    const int ch = static_cast<unsigned char>(sb->source[pos]);
    ++pos;
    sb->cursor = pos;
    const std::size_t chunk = sb->refillSingleChunk ? 0u : std::min<std::size_t>(3u, sb->source.size() - pos);
    sb->getStart = sb->source.data() + pos;
    sb->getCurrent = sb->getStart;
    sb->getEnd = sb->getStart + chunk;
    return ch;
}

std::int64_t APS5_VABI MockXsgetn(MockStreambuf* sb, char* dst, std::int64_t count) {
    ++sb->xsgetnCalls;
    if (sb->throwOnXsgetn)
        throw StreambufException("xsgetn fault");
    if (count <= 0)
        return 0;
    std::int64_t total = 0;
    while (total < count) {
        if (sb->getCurrent < sb->getEnd) {
            const std::size_t buffered = static_cast<std::size_t>(sb->getEnd - sb->getCurrent);
            const std::size_t take = std::min<std::size_t>(buffered, static_cast<std::size_t>(count - total));
            std::memcpy(dst + total, sb->getCurrent, take);
            sb->getCurrent += take;
            sb->cursor = CurrentPos(sb);
            total += static_cast<std::int64_t>(take);
        } else {
            const int ch = MockUflow(sb);
            if (ch == GuestEof)
                break;
            dst[total++] = static_cast<char>(ch);
        }
    }
    return total;
}

int APS5_VABI MockPbackfail(MockStreambuf* sb, int ch) {
    ++sb->pbackfailCalls;
    sb->lastPbackChar = ch;
    if (sb->throwOnPbackfail)
        throw StreambufException("pbackfail fault");
    std::size_t pos = CurrentPos(sb);
    if (!sb->allowPbackfail || pos == 0)
        return GuestEof;
    --pos;
    sb->cursor = pos;
    if (ch != GuestEof)
        sb->source[pos] = static_cast<char>(ch);
    sb->getStart = sb->source.data() + pos;
    sb->getCurrent = sb->getStart;
    sb->getEnd = sb->getStart + 1;
    return static_cast<unsigned char>(sb->source[pos]);
}

const MockStreambufVtable gMockVtable = [] {
    MockStreambufVtable table{};
    table.sync = MockSync;
    table.xsgetn = MockXsgetn;
    table.underflow = MockUnderflow;
    table.uflow = MockUflow;
    table.pbackfail = MockPbackfail;
    return table;
}();

void InitBuffered(MockStreambuf& sb, const char* text) {
    sb = MockStreambuf{};
    sb.vtable = &gMockVtable;
    sb.source = text;
    sb.getStart = sb.source.data();
    sb.getCurrent = sb.getStart;
    sb.getEnd = sb.getStart + sb.source.size();
}

void InitUnbuffered(MockStreambuf& sb, const char* text, bool singleChunk = true) {
    sb = MockStreambuf{};
    sb.vtable = &gMockVtable;
    sb.source = text;
    sb.refillSingleChunk = singleChunk;
}

class ReadOnlyPage {
    std::byte* memory = nullptr;
    std::size_t bytes = 0;

public:
    ReadOnlyPage() {
#ifdef _WIN32
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        bytes = info.dwPageSize;
        memory = static_cast<std::byte*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        Require(memory != nullptr, "VirtualAlloc failed");
#else
        const long page = sysconf(_SC_PAGESIZE);
        Require(page > 0, "sysconf page size failed");
        bytes = static_cast<std::size_t>(page);
        memory = static_cast<std::byte*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        Require(memory != MAP_FAILED, "mmap failed");
#endif
    }

    ~ReadOnlyPage() {
#ifdef _WIN32
        if (memory != nullptr)
            VirtualFree(memory, 0, MEM_RELEASE);
#else
        if (memory != nullptr)
            munmap(memory, bytes);
#endif
    }

    ReadOnlyPage(const ReadOnlyPage&) = delete;
    ReadOnlyPage& operator=(const ReadOnlyPage&) = delete;

    std::byte* Memory() const {
        return memory;
    }

    void LockReadOnly() const {
#ifdef _WIN32
        DWORD previous = 0;
        Require(VirtualProtect(memory, bytes, PAGE_READONLY, &previous) != 0, "VirtualProtect failed");
#else
        Require(mprotect(memory, bytes, PROT_READ) == 0, "mprotect failed");
#endif
    }
};

void TestDestructorAndSentry() {
    MockBasicIstreamExact exact;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED2Ev_nid_postfix(&exact);
    Require(exact.gcount == 77, "D2 must leave stream members intact");

    bool rejectedNull = false;
    try {
        _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED2Ev_nid_postfix(nullptr);
    } catch (const std::invalid_argument&) {
        rejectedNull = true;
    }
    Require(rejectedNull, "D2 must reject nullptr");

    MockStreambuf tieBuf;
    InitBuffered(tieBuf, "");
    MockIstreamFixture tieStream;
    tieStream.ios.rdbuf = &tieBuf;

    MockStreambuf inBuf;
    InitUnbuffered(inBuf, " \t\n\r\v\fXyz", false);
    MockIstreamFixture stream;
    stream.ios.rdbuf = &inBuf;
    stream.ios.tie = &tieStream;

    bool ok = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&ok, &stream, false);
    Require(ok && tieBuf.syncCalls == 1 && stream.ios.rdstate == GoodBit,
            "sentry must flush tie and skip C whitespace");
    Require(inBuf.getCurrent < inBuf.getEnd && *inBuf.getCurrent == 'X',
            "sentry skipws must leave the first non-whitespace byte buffered");

    tieBuf.syncResult = -1;
    stream.ios.fmtflags = GoodBit;
    ok = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&ok, &stream, false);
    Require(ok && tieBuf.syncCalls == 2 && tieStream.ios.rdstate == BadBit,
            "sentry failed tie flush must mark tie badbit");

    stream.ios.tie = nullptr;
    InitUnbuffered(inBuf, "   \t\n");
    stream.ios.rdbuf = &inBuf;
    stream.ios.fmtflags = SkipWs;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&ok, &stream, false);
    Require(!ok && stream.ios.rdstate == (FailBit | EofBit),
            "sentry hitting EOF during skipws must set failbit and eofbit");

    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&ok, &stream, true);
    Require(!ok && stream.ios.rdstate == (FailBit | EofBit),
            "sentry on non-good stream must keep failbit and set ok=false");
}

void TestGetAndPeek() {
    MockStreambuf sb;
    InitUnbuffered(sb, "Ab");
    MockBasicIstreamExact stream;
    stream.ios.rdbuf = &sb;

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv_nid_postfix(&stream) == 'A',
            "peek must return first byte via underflow");
    Require(stream.gcount == 0 && stream.ios.rdstate == GoodBit && sb.underflowCalls == 1,
            "peek must leave gcount=0 and state good");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(&stream) == 'A',
            "get must consume buffered peeked byte");
    Require(stream.gcount == 1 && stream.ios.rdstate == GoodBit && sb.uflowCalls == 0,
            "get on buffered byte must avoid uflow and set gcount=1");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(&stream) == 'b',
            "get at buffer end must call uflow");
    Require(stream.gcount == 1 && sb.uflowCalls == 1, "uflow get must set gcount=1");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv_nid_postfix(&stream) == GuestEof,
            "peek at EOF must return eof");
    Require(stream.gcount == 0 && stream.ios.rdstate == EofBit,
            "peek at EOF must set only eofbit");

    stream.ios.rdstate = GoodBit;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(&stream) == GuestEof,
            "get at EOF must return eof");
    Require(stream.gcount == 0 && stream.ios.rdstate == (FailBit | EofBit),
            "get at EOF must set failbit|eofbit and gcount=0");
}

void TestRead() {
    MockStreambuf sb;
    InitUnbuffered(sb, "hello world", false);
    MockIstreamFixture stream(24);
    stream.ios.rdbuf = &sb;

    std::array<char, 16> out{};
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl_nid_postfix(&stream, out.data(), 5) == &stream,
            "read must return self");
    Require(stream.gcount == 5 && stream.ios.rdstate == GoodBit && std::memcmp(out.data(), "hello", 5) == 0,
            "read exact count failed");

    out.fill(0);
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl_nid_postfix(&stream, out.data(), 10) == &stream,
            "short read must return self");
    Require(stream.gcount == 6 && stream.ios.rdstate == (FailBit | EofBit) && std::memcmp(out.data(), " world", 6) == 0,
            "short read must record gcount and failbit|eofbit");

    stream.ios.rdstate = GoodBit;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl_nid_postfix(&stream, out.data(), 0) == &stream,
            "zero read must succeed");
    Require(stream.gcount == 0 && stream.ios.rdstate == GoodBit, "zero read state mismatch");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl_nid_postfix(&stream, out.data(), -3) == &stream,
            "negative read must return self");
    Require(stream.gcount == 0 && stream.ios.rdstate == (FailBit | EofBit),
            "negative read must set failbit|eofbit");
}

void TestIgnore() {
    MockStreambuf sb;
    InitBuffered(sb, "abcd|efghij");
    MockIstreamFixture stream;
    stream.ios.rdbuf = &sb;

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(&stream, 10, '|') == &stream,
            "ignore until delimiter must return self");
    Require(stream.gcount == 5 && stream.ios.rdstate == GoodBit && *sb.getCurrent == 'e',
            "ignore must consume delimiter and update gcount");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(&stream, 3, 'Z') == &stream,
            "ignore count limit must return self");
    Require(stream.gcount == 3 && stream.ios.rdstate == GoodBit && *sb.getCurrent == 'h',
            "ignore count limit mismatch");

    InitUnbuffered(sb, "01234\0abc", false);
    sb.source = std::string("01234\0abc", 9);
    stream.ios.rdbuf = &sb;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(
                &stream, std::numeric_limits<std::int64_t>::max(), '\0') == &stream,
            "ignore unlimited until NUL failed");
    Require(stream.gcount == 6 && stream.ios.rdstate == GoodBit,
            "ignore unlimited until NUL must count NUL byte");

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(
                &stream, std::numeric_limits<std::int64_t>::max(), '!') == &stream,
            "ignore unlimited to EOF failed");
    Require(stream.gcount == 3 && stream.ios.rdstate == EofBit,
            "ignore reaching EOF must set eofbit");

    stream.ios.rdstate = GoodBit;
    InitBuffered(sb, "stay");
    stream.ios.rdbuf = &sb;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(&stream, 0, 's');
    Require(stream.gcount == 0 && stream.ios.rdstate == GoodBit && sb.getCurrent == sb.getStart,
            "ignore(0) must leave stream position unchanged");
}

void TestUngetAndPutback() {
    MockStreambuf sb;
    InitBuffered(sb, "abc");
    sb.getCurrent = sb.getStart + 2;
    MockBasicIstreamExact stream;
    stream.ios.rdbuf = &sb;
    stream.ios.rdstate = EofBit;

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE5ungetEv_nid_postfix(&stream) == &stream,
            "unget must return self");
    Require(stream.ios.rdstate == GoodBit && stream.gcount == 0 && sb.getCurrent == sb.getStart + 1 && sb.pbackfailCalls == 0,
            "buffered unget must clear eofbit and decrement cursor");

    stream.ios.rdstate = EofBit;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7putbackEc_nid_postfix(&stream, 'a') == &stream,
            "matching putback must return self");
    Require(stream.ios.rdstate == GoodBit && sb.getCurrent == sb.getStart && sb.pbackfailCalls == 0,
            "matching putback must decrement cursor without pbackfail");

    InitBuffered(sb, "xyz");
    sb.cursor = 2;
    sb.getCurrent = sb.getStart + 2;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7putbackEc_nid_postfix(&stream, 'Q') == &stream,
            "mismatching putback must call pbackfail");
    Require(stream.ios.rdstate == GoodBit && sb.pbackfailCalls == 1 && sb.lastPbackChar == 'Q' && sb.source[1] == 'Q',
            "mismatching putback did not route through pbackfail");

    sb.allowPbackfail = false;
    sb.getStart = sb.source.data();
    sb.getCurrent = sb.getStart;
    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE5ungetEv_nid_postfix(&stream) == &stream,
            "failed unget must return self");
    Require(stream.ios.rdstate == BadBit, "failed pbackfail must set badbit");

    stream.ios.rdstate = EofBit | FailBit;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7putbackEc_nid_postfix(&stream, 'x');
    Require(stream.ios.rdstate == FailBit,
            "putback with failbit set must clear eofbit and keep failbit");
}

void TestExceptionsAndGuestGuards() {
    MockStreambuf sb;
    InitUnbuffered(sb, "x");
    sb.throwOnUnderflow = true;
    MockIstreamFixture stream;
    stream.ios.rdbuf = &sb;
    stream.ios.exceptions = GoodBit;

    Require(_ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv_nid_postfix(&stream) == GuestEof,
            "throwing underflow with badbit masked must return eof");
    Require(stream.ios.rdstate == BadBit, "throwing underflow must set badbit");

    stream.ios.rdstate = GoodBit;
    stream.ios.exceptions = BadBit;
    bool rethrew = false;
    try {
        _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv_nid_postfix(&stream);
    } catch (const StreambufException&) {
        rethrew = true;
    }
    Require(rethrew && stream.ios.rdstate == BadBit,
            "throwing underflow with badbit enabled must rethrow original exception");

    sb.throwOnUflow = true;
    stream.ios.rdstate = GoodBit;
    rethrew = false;
    try {
        _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(&stream);
    } catch (const StreambufException&) {
        rethrew = true;
    }
    Require(rethrew && stream.ios.rdstate == BadBit && stream.gcount == 0,
            "throwing get must set badbit and rethrow");

    ReadOnlyPage page;
    auto* roStream = new (page.Memory()) MockBasicIstreamExact{};
    roStream->ios.rdbuf = &sb;
    page.LockReadOnly();

    bool rejectedRo = false;
    try {
        _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(roStream);
    } catch (const std::invalid_argument&) {
        rejectedRo = true;
    }
    Require(rejectedRo, "read-only stream must throw invalid_argument cleanly");
}

}

int main() {
    TestDestructorAndSentry();
    TestGetAndPeek();
    TestRead();
    TestIgnore();
    TestUngetAndPutback();
    TestExceptionsAndGuestGuards();
    std::puts("libc++ basic_istream input ABI checks passed");
    return 0;
}
