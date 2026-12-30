#pragma once
// Helper.h : constants, structs and functions shared by more than one program.
#include <iostream>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

// ---- Constants ----
const int32_t MAX_VARS_PER_FRAME = 16;
const int32_t MAX_STACK_DEPTH = 64;
const int32_t MAX_FUNCS = 128;
const int32_t IO_BUFFER_SIZE = 64 * 1024;
const int32_t MAX_NAME_BYTES = 1 << 20; // sanity limit when reading a .tdbg file

// ---- Program state (server writes it, client reads it) ----
struct Variable
{
    std::string name;
    int32_t value = 0;
};
struct Frame
{
    std::string func_name;
    int32_t argc = 0;
    Variable argv[MAX_VARS_PER_FRAME];
    int32_t returnLine = 0; // byte offset in resolve.bin to continue from
    Variable locals[MAX_VARS_PER_FRAME];
    int32_t localCount = 0;
};
struct Snapshot
{
    Frame callStack[MAX_STACK_DEPTH]; // [0] is the top of the stack
    int32_t stackDepth = 0;
};
struct TTDBHeader
{
    char magic[4]; // "TTDB"
    int32_t version;
    int32_t stepCount;
    int64_t indexOffset;
};

// ---- resolve.bin bookkeeping ----
struct FuncEntry
{
    std::string funcName;
    int64_t byteOffsetInResolveBin; // where this function's FUNC header record sits
};
struct PendingPatch
{
    int64_t byteOffsetOfOffsetField; // where in resolve.bin to seek back and overwrite
    std::string targetFuncName;
};

// ---- CRC-32 checksum ----
struct Crc32
{
    uint32_t value = 0xFFFFFFFFu;
    void update(const char* data, size_t n)
    {
        for (size_t i = 0; i < n; i++)
        {
            value ^= (unsigned char)data[i];
            for (int bit = 0; bit < 8; bit++)
                value = (value >> 1) ^ (0xEDB88320u & (0u - (value & 1u)));
        }
    }
    uint32_t result() const { return ~value; }
};

// Holds back the last 4 bytes of a stream, because they are the checksum.
// Every other byte is passed on to sink(data, length), which returns false to stop.
struct TrailerChecker
{
    Crc32 crc;
    char tail[4];
    size_t held = 0;

    template <typename Sink>
    bool feed(const char* data, size_t n, Sink sink)
    {
        size_t release = (held + n > 4) ? held + n - 4 : 0;
        size_t fromTail = release < held ? release : held;
        if (fromTail > 0)
        {
            crc.update(tail, fromTail);
            if (!sink(tail, fromTail))
                return false;
            memmove(tail, tail + fromTail, held - fromTail);
            held -= fromTail;
        }
        size_t fromData = release - fromTail;
        if (fromData > 0)
        {
            crc.update(data, fromData);
            if (!sink(data, fromData))
                return false;
        }
        memcpy(tail + held, data + fromData, n - fromData);
        held += n - fromData;
        return true;
    }
    bool verify() const
    {
        if (held != 4)
            return false;
        uint32_t got = 0;
        for (int i = 0; i < 4; i++)
            got |= (uint32_t)(unsigned char)tail[i] << (8 * i);
        return got == crc.result();
    }
};

// ---- Socket helpers ----
inline bool sendAll(int sock, const char* buf, size_t n)
{
    size_t done = 0;
    while (done < n)
    {
        ssize_t sent = send(sock, buf + done, n - done, MSG_NOSIGNAL);
        if (sent <= 0)
            return false;
        done += (size_t)sent;
    }
    return true;
}
inline bool sendChecksum(int sock, uint32_t sum)
{
    char out[4];
    for (int i = 0; i < 4; i++)
        out[i] = (char)((sum >> (8 * i)) & 0xFF);
    return sendAll(sock, out, 4);
}
// Sends [status 1][message][crc]
inline bool sendError(int sock, const std::string& message)
{
    std::string body = std::string(1, (char)1) + message;
    Crc32 crc;
    crc.update(body.data(), body.size());
    return sendAll(sock, body.data(), body.size()) && sendChecksum(sock, crc.result());
}
// Sends [status 0][file bytes][crc] one buffer at a time
inline bool sendFile(int sock, const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f)
        return false;
    char status = 0;
    Crc32 crc;
    crc.update(&status, 1);
    bool ok = sendAll(sock, &status, 1);
    char buf[IO_BUFFER_SIZE];
    size_t got;
    while (ok && (got = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        crc.update(buf, got);
        ok = sendAll(sock, buf, got);
    }
    ok = ok && !ferror(f);
    fclose(f);
    return ok && sendChecksum(sock, crc.result());
}
inline void setRecvTimeout(int sock, int seconds)
{
    timeval tv{ seconds, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
