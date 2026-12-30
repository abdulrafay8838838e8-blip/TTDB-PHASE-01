#pragma once
// Helper.h : constants, structs and functions shared by more than one program.
#include <iostream>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstring>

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
