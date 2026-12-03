#include "prx/libc/include/LibcxxIstream.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/GuestPtr.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace {

constexpr int GuestEof = -1;
constexpr std::uint32_t IosGoodBit = 0x0;
constexpr std::uint32_t IosBadBit = 0x1;
constexpr std::uint32_t IosEofBit = 0x2;
constexpr std::uint32_t IosFailBit = 0x4;
constexpr std::uint32_t IosSkipWs = 0x1000;

struct GuestStreambuf;

struct GuestStreambufVtable {
    std::uintptr_t beforeSync[6];
    int (APS5_VABI* sync)(GuestStreambuf*);
    std::uintptr_t showmanyc;
    std::int64_t (APS5_VABI* xsgetn)(GuestStreambuf*, char*, std::int64_t);
    int (APS5_VABI* underflow)(GuestStreambuf*);
    int (APS5_VABI* uflow)(GuestStreambuf*);
    int (APS5_VABI* pbackfail)(GuestStreambuf*, int);
};

struct GuestStreambuf {
    const GuestStreambufVtable* vtable;
    void* locale;
    char* getStart;
    char* getCurrent;
    char* getEnd;
    char* putStart;
    char* putCurrent;
    char* putEnd;
};

struct GuestIos {
    const void* vtable;
    std::uint32_t fmtflags;
    std::uint32_t padding0;
    std::int64_t precision;
    std::int64_t width;
    std::uint32_t rdstate;
    std::uint32_t exceptions;
    GuestStreambuf* rdbuf;
    std::byte iosRest[0x58];
    void* tie;
    int fill;
    std::uint32_t padding1;
};

struct GuestIstream {
    const void* vtable;
    std::int64_t gcount;
};

static_assert(sizeof(GuestStreambuf) == 64);
static_assert(offsetof(GuestStreambuf, getStart) == 0x10);
static_assert(offsetof(GuestStreambuf, getCurrent) == 0x18);
static_assert(offsetof(GuestStreambuf, getEnd) == 0x20);
static_assert(offsetof(GuestStreambufVtable, sync) == 0x30);
static_assert(offsetof(GuestStreambufVtable, xsgetn) == 0x40);
static_assert(offsetof(GuestStreambufVtable, underflow) == 0x48);
static_assert(offsetof(GuestStreambufVtable, uflow) == 0x50);
static_assert(offsetof(GuestStreambufVtable, pbackfail) == 0x58);
static_assert(offsetof(GuestIos, fmtflags) == 0x08);
static_assert(offsetof(GuestIos, rdstate) == 0x20);
static_assert(offsetof(GuestIos, exceptions) == 0x24);
static_assert(offsetof(GuestIos, rdbuf) == 0x28);
static_assert(offsetof(GuestIos, tie) == 0x88);
static_assert(offsetof(GuestIos, fill) == 0x90);
static_assert(sizeof(GuestIos) == 0x98);
static_assert(offsetof(GuestIstream, gcount) == 0x08);

template <typename T>
T ReadGuest(const T* address, const char* context) {
    T value{};
    if (!GuestPtr<const T>(address).CopyIn(value))
        throw std::invalid_argument(context);
    return value;
}

template <typename Method>
Method ReadVirtual(const GuestStreambuf& stream, Method GuestStreambufVtable::*slot) {
    const auto method = ReadGuest(stream.vtable, "libc++ streambuf: unreadable vtable").*slot;
    if (method == nullptr)
        throw std::invalid_argument("libc++ streambuf: missing virtual function");
    return method;
}

struct IosLocation {
    GuestIos* address;
    GuestIos data;
};

IosLocation ReadBasicIos(void* derived) {
    if (derived == nullptr)
        throw std::invalid_argument("libc++ basic_istream: null stream");
    const auto vptr = ReadGuest(static_cast<const void* const*>(derived), "libc++ basic_istream: unreadable vptr");
    const auto vptrAddress = reinterpret_cast<std::uintptr_t>(vptr);
    if (vptr == nullptr || vptrAddress < 3 * sizeof(std::ptrdiff_t))
        throw std::invalid_argument("libc++ basic_istream: invalid vptr");
    const auto vbaseOffset = ReadGuest(
        reinterpret_cast<const std::ptrdiff_t*>(vptrAddress - 3 * sizeof(std::ptrdiff_t)),
        "libc++ basic_istream: unreadable vbase offset");
    const auto derivedAddress = reinterpret_cast<std::uintptr_t>(derived);
    if (vbaseOffset < 0) {
        const auto back = static_cast<std::size_t>(-(vbaseOffset + 1)) + 1u;
        if (back > derivedAddress)
            throw std::invalid_argument("libc++ basic_istream: invalid negative vbase offset");
        const auto iosPtr = reinterpret_cast<GuestIos*>(derivedAddress - back);
        return {iosPtr, ReadGuest(iosPtr, "libc++ basic_istream: unreadable basic_ios")};
    }
    const auto forward = static_cast<std::size_t>(vbaseOffset);
    if (forward > std::numeric_limits<std::uintptr_t>::max() - derivedAddress)
        throw std::invalid_argument("libc++ basic_istream: vbase offset overflow");
    const auto iosPtr = reinterpret_cast<GuestIos*>(derivedAddress + forward);
    return {iosPtr, ReadGuest(iosPtr, "libc++ basic_istream: unreadable basic_ios")};
}

void WriteGcount(void* stream, std::int64_t count) {
    if (stream == nullptr)
        throw std::invalid_argument("libc++ basic_istream: null stream");
    auto* const gcountAddress = &static_cast<GuestIstream*>(stream)->gcount;
    if (!GuestPtr<std::int64_t>(gcountAddress).CopyOut(count))
        throw std::invalid_argument("libc++ basic_istream: unwritable gcount");
}

void WriteRdstateNoThrow(GuestIos* iosPtr, const GuestIos& ios, std::uint32_t state) {
    const std::uint32_t effective = ios.rdbuf != nullptr ? state : (state | IosBadBit);
    if (!GuestPtr<std::uint32_t>(&iosPtr->rdstate).CopyOut(effective))
        throw std::invalid_argument("libc++ basic_istream: unwritable iostate");
}

void ClearState(GuestIos* iosPtr, const GuestIos& ios, std::uint32_t state) {
    const std::uint32_t effective = ios.rdbuf != nullptr ? state : (state | IosBadBit);
    if (!GuestPtr<std::uint32_t>(&iosPtr->rdstate).CopyOut(effective))
        throw std::invalid_argument("libc++ basic_istream: unwritable iostate");
    if ((effective & ios.exceptions) != 0)
        NotImplemented_nid_no_patch("ios_base::failure");
}

void SetState(void* stream, std::uint32_t addedState) {
    if (addedState == 0)
        return;
    const auto ios = ReadBasicIos(stream);
    ClearState(ios.address, ios.data, ios.data.rdstate | addedState);
}

bool RecordBadbitCatch(void* stream, std::uint32_t extraState) {
    const auto ios = ReadBasicIos(stream);
    WriteRdstateNoThrow(ios.address, ios.data, ios.data.rdstate | extraState | IosBadBit);
    return (ios.data.exceptions & IosBadBit) != 0;
}

bool IsAsciiSpace(int character) {
    return character == ' ' || (character >= '\t' && character <= '\r');
}

int BufferSgetc(GuestStreambuf* sb) {
    const auto stream = ReadGuest(sb, "libc++ streambuf: unreadable streambuf");
    const auto cur = reinterpret_cast<std::uintptr_t>(stream.getCurrent);
    const auto end = reinterpret_cast<std::uintptr_t>(stream.getEnd);
    if (cur < end) {
        const auto byte = ReadGuest(reinterpret_cast<const unsigned char*>(stream.getCurrent), "libc++ streambuf: unreadable get byte");
        return static_cast<int>(byte);
    }
    return ReadVirtual(stream, &GuestStreambufVtable::underflow)(sb);
}

int BufferSbumpc(GuestStreambuf* sb) {
    const auto stream = ReadGuest(sb, "libc++ streambuf: unreadable streambuf");
    const auto cur = reinterpret_cast<std::uintptr_t>(stream.getCurrent);
    const auto end = reinterpret_cast<std::uintptr_t>(stream.getEnd);
    if (cur < end) {
        const auto byte = ReadGuest(reinterpret_cast<const unsigned char*>(stream.getCurrent), "libc++ streambuf: unreadable get byte");
        if (!GuestPtr<char*>(&sb->getCurrent).CopyOut(stream.getCurrent + 1))
            throw std::invalid_argument("libc++ streambuf: unwritable get pointer");
        return static_cast<int>(byte);
    }
    return ReadVirtual(stream, &GuestStreambufVtable::uflow)(sb);
}

int BufferSungetc(GuestStreambuf* sb) {
    const auto stream = ReadGuest(sb, "libc++ streambuf: unreadable streambuf");
    const auto start = reinterpret_cast<std::uintptr_t>(stream.getStart);
    const auto cur = reinterpret_cast<std::uintptr_t>(stream.getCurrent);
    if (start < cur) {
        char* const prev = stream.getCurrent - 1;
        const auto byte = ReadGuest(reinterpret_cast<const unsigned char*>(prev), "libc++ streambuf: unreadable putback byte");
        if (!GuestPtr<char*>(&sb->getCurrent).CopyOut(prev))
            throw std::invalid_argument("libc++ streambuf: unwritable get pointer");
        return static_cast<int>(byte);
    }
    return ReadVirtual(stream, &GuestStreambufVtable::pbackfail)(sb, GuestEof);
}

int BufferSputbackc(GuestStreambuf* sb, char character) {
    const auto stream = ReadGuest(sb, "libc++ streambuf: unreadable streambuf");
    const auto start = reinterpret_cast<std::uintptr_t>(stream.getStart);
    const auto cur = reinterpret_cast<std::uintptr_t>(stream.getCurrent);
    if (start < cur) {
        char* const prev = stream.getCurrent - 1;
        const auto existing = ReadGuest(prev, "libc++ streambuf: unreadable putback byte");
        if (existing == character) {
            if (!GuestPtr<char*>(&sb->getCurrent).CopyOut(prev))
                throw std::invalid_argument("libc++ streambuf: unwritable get pointer");
            return static_cast<int>(static_cast<unsigned char>(character));
        }
    }
    return ReadVirtual(stream, &GuestStreambufVtable::pbackfail)(sb, static_cast<int>(static_cast<unsigned char>(character)));
}

void FlushTie(void* tie) {
    const auto tieIos = ReadBasicIos(tie);
    if (tieIos.data.rdbuf == nullptr)
        return;
    const auto buf = ReadGuest(tieIos.data.rdbuf, "libc++ streambuf: unreadable tied streambuf");
    if (ReadVirtual(buf, &GuestStreambufVtable::sync)(tieIos.data.rdbuf) == -1) {
        const auto updated = ReadBasicIos(tie);
        ClearState(updated.address, updated.data, updated.data.rdstate | IosBadBit);
    }
}

bool ConstructSentry(void* sentrySelf, void* stream, bool noskipws) {
    if (!GuestPtr<bool>(sentrySelf).CopyOut(false))
        throw std::invalid_argument("libc++ basic_istream::sentry: unwritable object");
    auto ios = ReadBasicIos(stream);
    if (ios.data.rdstate != IosGoodBit) {
        ClearState(ios.address, ios.data, ios.data.rdstate | IosFailBit);
        return false;
    }
    if (ios.data.tie != nullptr)
        FlushTie(ios.data.tie);
    ios = ReadBasicIos(stream);
    if (ios.data.rdstate == IosGoodBit && !noskipws && (ios.data.fmtflags & IosSkipWs) != 0) {
        if (ios.data.rdbuf == nullptr) {
            ClearState(ios.address, ios.data, ios.data.rdstate | IosFailBit | IosEofBit);
            return false;
        }
        while (true) {
            const int ch = BufferSgetc(ios.data.rdbuf);
            if (ch == GuestEof) {
                ClearState(ios.address, ios.data, ios.data.rdstate | IosFailBit | IosEofBit);
                break;
            }
            if (!IsAsciiSpace(ch))
                break;
            BufferSbumpc(ios.data.rdbuf);
        }
        ios = ReadBasicIos(stream);
    }
    const bool ok = ios.data.rdstate == IosGoodBit;
    if (!GuestPtr<bool>(sentrySelf).CopyOut(ok))
        throw std::invalid_argument("libc++ basic_istream::sentry: unwritable object");
    return ok;
}

}

extern "C" {

void APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED2Ev_nid_postfix(void* self) {
    if (self == nullptr)
        throw std::invalid_argument("libc++ basic_istream: null object");
}

void APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(
    void* self, void* stream, bool noskipws) {
    ConstructSentry(self, stream, noskipws);
}

int APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv_nid_postfix(void* self) {
    WriteGcount(self, 0);
    int result = GuestEof;
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (!sentryOk)
        return result;

    std::uint32_t state = IosGoodBit;
    try {
        const auto ios = ReadBasicIos(self);
        if (ios.data.rdbuf == nullptr) {
            state |= IosBadBit;
        } else {
            result = BufferSbumpc(ios.data.rdbuf);
            if (result == GuestEof)
                state |= IosFailBit | IosEofBit;
            else
                WriteGcount(self, 1);
        }
    } catch (...) {
        if (RecordBadbitCatch(self, IosGoodBit))
            throw;
        return result;
    }
    SetState(self, state);
    return result;
}

int APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv_nid_postfix(void* self) {
    WriteGcount(self, 0);
    int result = GuestEof;
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (!sentryOk)
        return result;

    std::uint32_t state = IosGoodBit;
    try {
        const auto ios = ReadBasicIos(self);
        if (ios.data.rdbuf == nullptr) {
            state |= IosBadBit;
        } else {
            result = BufferSgetc(ios.data.rdbuf);
            if (result == GuestEof)
                state |= IosEofBit;
        }
    } catch (...) {
        if (RecordBadbitCatch(self, state))
            throw;
        return result;
    }
    SetState(self, state);
    return result;
}

void* APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl_nid_postfix(
    void* self, char* destination, std::int64_t count) {
    WriteGcount(self, 0);
    std::uint32_t state = IosGoodBit;
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (sentryOk) {
        try {
            const auto ios = ReadBasicIos(self);
            if (ios.data.rdbuf == nullptr) {
                state |= IosBadBit;
            } else {
                const auto stream = ReadGuest(ios.data.rdbuf, "libc++ streambuf: unreadable streambuf");
                const auto got = ReadVirtual(stream, &GuestStreambufVtable::xsgetn)(ios.data.rdbuf, destination, count);
                WriteGcount(self, got);
                if (got != count)
                    state |= IosFailBit | IosEofBit;
            }
        } catch (...) {
            if (RecordBadbitCatch(self, state))
                throw;
            return self;
        }
    } else {
        state |= IosFailBit;
    }
    SetState(self, state);
    return self;
}

void* APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE5ungetEv_nid_postfix(void* self) {
    WriteGcount(self, 0);
    auto ios = ReadBasicIos(self);
    std::uint32_t state = ios.data.rdstate & ~IosEofBit;
    ClearState(ios.address, ios.data, state);
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (sentryOk) {
        try {
            ios = ReadBasicIos(self);
            if (ios.data.rdbuf == nullptr || BufferSungetc(ios.data.rdbuf) == GuestEof)
                state |= IosBadBit;
        } catch (...) {
            if (RecordBadbitCatch(self, state))
                throw;
            return self;
        }
    } else {
        state |= IosFailBit;
    }
    SetState(self, state);
    return self;
}

void* APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli_nid_postfix(
    void* self, std::int64_t count, int delimiter) {
    WriteGcount(self, 0);
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (!sentryOk)
        return self;

    std::uint32_t state = IosGoodBit;
    std::int64_t consumed = 0;
    try {
        const auto ios = ReadBasicIos(self);
        auto* const sb = ios.data.rdbuf;
        if (sb == nullptr) {
            state |= IosBadBit;
        } else {
            const bool unlimited = count == std::numeric_limits<std::int64_t>::max();
            const bool matchDelimiter = delimiter >= 0 && delimiter <= 255;
            std::array<char, 4096> chunk{};
            while (unlimited || consumed < count) {
                const auto stream = ReadGuest(sb, "libc++ streambuf: unreadable streambuf");
                const auto cur = reinterpret_cast<std::uintptr_t>(stream.getCurrent);
                const auto end = reinterpret_cast<std::uintptr_t>(stream.getEnd);
                if (cur < end) {
                    const std::size_t buffered = end - cur;
                    const std::size_t limit = unlimited
                        ? chunk.size()
                        : static_cast<std::size_t>(std::min<std::int64_t>(count - consumed, static_cast<std::int64_t>(chunk.size())));
                    const std::size_t step = std::min(buffered, limit);
                    if (!GuestBytes(stream.getCurrent).CopyIn(chunk.data(), step))
                        throw std::invalid_argument("libc++ streambuf: unreadable get buffer");
                    const void* hit = matchDelimiter ? std::memchr(chunk.data(), delimiter, step) : nullptr;
                    const std::size_t advance = hit != nullptr
                        ? static_cast<std::size_t>(static_cast<const char*>(hit) - chunk.data()) + 1u
                        : step;
                    if (!GuestPtr<char*>(&sb->getCurrent).CopyOut(stream.getCurrent + advance))
                        throw std::invalid_argument("libc++ streambuf: unwritable get pointer");
                    const auto add = static_cast<std::int64_t>(advance);
                    consumed = consumed <= std::numeric_limits<std::int64_t>::max() - add
                        ? consumed + add
                        : std::numeric_limits<std::int64_t>::max();
                    if (hit != nullptr)
                        break;
                    continue;
                }
                const int ch = ReadVirtual(stream, &GuestStreambufVtable::uflow)(sb);
                if (ch == GuestEof) {
                    state |= IosEofBit;
                    break;
                }
                if (consumed < std::numeric_limits<std::int64_t>::max())
                    ++consumed;
                if (ch == delimiter)
                    break;
            }
            WriteGcount(self, consumed);
        }
    } catch (...) {
        WriteGcount(self, consumed);
        if (RecordBadbitCatch(self, state))
            throw;
        return self;
    }
    SetState(self, state);
    return self;
}

void* APS5_VABI _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7putbackEc_nid_postfix(
    void* self, char character) {
    WriteGcount(self, 0);
    auto ios = ReadBasicIos(self);
    std::uint32_t state = ios.data.rdstate & ~IosEofBit;
    ClearState(ios.address, ios.data, state);
    bool sentryOk = false;
    _ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b_nid_postfix(&sentryOk, self, true);
    if (sentryOk) {
        try {
            ios = ReadBasicIos(self);
            if (ios.data.rdbuf == nullptr || BufferSputbackc(ios.data.rdbuf, character) == GuestEof)
                state |= IosBadBit;
        } catch (...) {
            if (RecordBadbitCatch(self, state))
                throw;
            return self;
        }
    } else {
        state |= IosFailBit;
    }
    SetState(self, state);
    return self;
}

}
