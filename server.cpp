// ======================= TIME-TRAVEL DEBUGGER - SERVER =======================
// Pipeline this file implements, top to bottom:
//   0. Receive  -- stream the client's bytes straight to source.bin on disk
//   1. Pass 0X0 -- validity check (FUNC/FUNC_END matching)
//   2. Pass 0X1 -- resolve(): copy every source line into resolve.bin as [offset][size][string], then patch CALL targets
//   3. Pass 0X2 -- execute resolve.bin one line at a time, take a snapshot -> Timeline
//   4. Pass 0X3 -- serialize Timeline -> session.tdbg (header + snapshot records + dense index)

#include <fstream>
#include <cctype>
#include <cstdlib>
#include <stdexcept>
#include "helper.h"
using namespace std;

const int32_t MAX_TOKENS = MAX_VARS_PER_FRAME + 2; // kW + func_name + upto 16 params/args
const int32_t MAX_PATCHES = MAX_FUNCS * 4;
const uint64_t MAX_SOURCE_BYTES = 15ULL * 1024 * 1024;
const int32_t SOCKET_TIMEOUT_SEC = 5;
const int32_t MAX_STEPS = 2000; // every snapshot is large, so cap how many we keep in memory

// ---- Custom data structures ----

// Stack: backs the live Call Stack during execution
template <typename T>
class Stack
{
    struct Node
    {
        T data;
        Node* next;
    };
    Node* top;
    int32_t count;

public:
    Stack()
    {
        top = nullptr;
        count = 0;
    }
    ~Stack()
    {
        while (top != nullptr)
        {
            Node* n = top;
            top = n->next;
            delete n;
        }
    }
    Stack(const Stack&) = delete;
    Stack& operator=(const Stack&) = delete;

    void push(const T& val)
    {
        if (count >= MAX_STACK_DEPTH)
            throw runtime_error("stack overflow");
        top = new Node{ val, top };
        count++;
    }
    T pop()
    {
        if (isEmpty())
            throw runtime_error("pop on empty stack");
        Node* n = top;
        T value = n->data;
        top = n->next;
        delete n;
        count--;
        return value;
    }
    T& peek()
    {
        if (isEmpty())
            throw runtime_error("peek on empty stack");
        return top->data;
    }
    bool isEmpty()
    {
        return top == nullptr;
    }
    int32_t depth()
    {
        return count;
    }
    // copies every frame, top to bottom, into out[] and returns how many were written
    int32_t snapshot_into(T out[], int32_t maxLen)
    {
        int32_t written = 0;
        Node* cur = top;
        while (cur != nullptr && written < maxLen)
        {
            out[written] = cur->data;
            written++;
            cur = cur->next;
        }
        return written;
    }
};

// Timeline : doubly linked list of Snapshots
struct TimelineNode
{
    Snapshot* data;
    TimelineNode* next;
    TimelineNode* prev;
};
class Timeline
{
    TimelineNode* head, * tail;
    int32_t stepCount;

public:
    Timeline()
    {
        head = tail = nullptr;
        stepCount = 0;
    }
    ~Timeline()
    {
        while (head != nullptr)
        {
            TimelineNode* n = head;
            head = n->next;
            delete n->data;
            delete n;
        }
    }
    Timeline(const Timeline&) = delete;
    Timeline& operator=(const Timeline&) = delete;

    void record(Snapshot* s)
    {
        TimelineNode* n = new TimelineNode{ s, nullptr, tail };
        if (tail != nullptr)
            tail->next = n;
        else
            head = n;
        tail = n;
        stepCount++;
    }
    TimelineNode* begin()
    {
        return head;
    }
    int32_t getStepCount()
    {
        return stepCount;
    }
};

// PASS 0x0: READING source.bin + VALIDITY CHECK
bool readSourceLine(ifstream& in, string& out)
{
    // reads the next nonblank line
    string line;
    while (getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        bool blank = true;
        for (size_t i = 0; i < line.size(); i++)
        {
            if (!isspace((unsigned char)line[i]))
            {
                blank = false;
                break;
            }
        }
        if (!blank)
        {
            out = line;
            return true;
        }
    }
    return false;
}
// returns the n-th word of a line (0 = first), or "" if there is none
string wordAt(const string& line, int n)
{
    size_t i = 0, len = line.size();
    for (int w = 0;; w++)
    {
        while (i < len && isspace((unsigned char)line[i]))
            i++;
        size_t start = i;
        while (i < len && !isspace((unsigned char)line[i]))
            i++;
        if (w == n || start == len)
            return line.substr(start, i - start);
    }
}
string firstWord(const string& line)
{
    return wordAt(line, 0);
}
string secondWord(const string& line)
{
    return wordAt(line, 1);
}
bool validateProgram(const char* sourcePath, string& err)
{
    // every func has exactly one func_end and nested funcs are not allowed
    ifstream in(sourcePath);
    if (!in.is_open())
    {
        err = string("cannot open ") + sourcePath;
        return false;
    }
    bool inFunc = false;
    int32_t funcCount = 0;
    string line;
    while (readSourceLine(in, line))
    {
        string keyWord = firstWord(line);
        if (keyWord == "func")
        {
            if (inFunc)
                err = "nested func -> " + line;
            else if (secondWord(line).empty())
                err = "func without a name";
            else if (++funcCount > MAX_FUNCS)
                err = "too many functions";
            inFunc = true;
        }
        else if (keyWord == "func_end")
        {
            if (!inFunc)
                err = "func_end without matching func";
            inFunc = false;
        }
        if (!err.empty())
            return false;
    }
    if (inFunc)
    {
        err = "func is missing its func_end";
        return false;
    }
    return true;
}

// PASS 0x1: RESOLVE() -> resolve.bin
int64_t writeResolveRecord(FILE* f, int64_t offsetField, const string& text)
{
    // writes one [offset(8B)][size(4B)][string] record, returns where the record starts
    int64_t position = (int64_t)ftell(f);
    int32_t size = (int32_t)text.size();
    fwrite(&offsetField, sizeof(int64_t), 1, f);
    fwrite(&size, sizeof(int32_t), 1, f);
    if (size > 0)
        fwrite(text.data(), 1, (size_t)size, f);
    return position;
}
int64_t readResolveRecord(FILE* f, string& outText)
{
    // reads one record and advances past it, returns the offset field (-1 on end/error)
    outText.clear();
    int64_t offsetField;
    int32_t size;
    if (fread(&offsetField, sizeof(int64_t), 1, f) != 1)
        return -1;
    if (fread(&size, sizeof(int32_t), 1, f) != 1 || size < 0)
        return -1;
    if (size > 0)
    {
        outText.resize((size_t)size);
        if (fread(&outText[0], 1, (size_t)size, f) != (size_t)size)
        {
            outText.clear();
            return -1;
        }
    }
    return offsetField;
}
int32_t findFunc(const FuncEntry funcs[], int32_t count, const string& name)
{
    for (int32_t i = 0; i < count; i++)
        if (funcs[i].funcName == name)
            return i;
    return -1;
}
// Returns the byte offset of main's FUNC record, or -1 with err filled in.
// Each record's offset field holds its own position, except CALL records,
// which are patched to hold the position of the function being called.
int64_t resolveProgram(const char* sourcePath, const char* resolveBinPath, string& err)
{
    ifstream in(sourcePath);
    FILE* out = fopen(resolveBinPath, "wb");
    if (!in.is_open() || !out)
    {
        if (out)
            fclose(out);
        err = "cannot open files for resolving";
        return -1;
    }

    FuncEntry funcArray[MAX_FUNCS];
    int32_t funcCount = 0;
    PendingPatch patches[MAX_PATCHES];
    int32_t patchCount = 0;

    string line;
    while (err.empty() && readSourceLine(in, line))
    {
        int64_t position = (int64_t)ftell(out);
        string keyWord = firstWord(line);
        if (keyWord == "func")
        {
            if (findFunc(funcArray, funcCount, secondWord(line)) != -1)
                err = "function defined twice: " + secondWord(line);
            else if (funcCount >= MAX_FUNCS)
                err = "too many functions";
            else
                funcArray[funcCount++] = { secondWord(line), position };
        }
        else if (keyWord == "call")
        {
            if (patchCount >= MAX_PATCHES)
                err = "too many call instructions";
            else
                patches[patchCount++] = { position, secondWord(line) }; // offset field is first in the record
        }
        writeResolveRecord(out, position, line);
    }

    for (int32_t i = 0; err.empty() && i < patchCount; i++)
    {
        int32_t target = findFunc(funcArray, funcCount, patches[i].targetFuncName);
        if (target == -1)
        {
            err = "call to undefined function: " + patches[i].targetFuncName;
            break;
        }
        fseek(out, (long)patches[i].byteOffsetOfOffsetField, SEEK_SET);
        fwrite(&funcArray[target].byteOffsetInResolveBin, sizeof(int64_t), 1, out);
    }
    fclose(out);

    int32_t mainIndex = findFunc(funcArray, funcCount, "main");
    if (err.empty() && mainIndex == -1)
        err = "no main function";
    return err.empty() ? funcArray[mainIndex].byteOffsetInResolveBin : -1;
}

// PASS 0x2: EXECUTION (tokenization happens here)
enum TokenType
{
    KEYWORD,
    IDENTIFIER,
    PARAM
};
struct Token
{
    TokenType type;
    string text;
};
bool executeProgram(const char* resolveBinPath, int64_t mainOffset, Timeline& timeline, string& err)
{
    (void)resolveBinPath; (void)mainOffset; (void)timeline;
    err = "execution not implemented yet";
    return false;
}

// PASS 0x3: SERIALIZE TIMELINE
bool writeTdbg(Timeline& timeline, const char* tdbgPath)
{
    (void)timeline; (void)tdbgPath;
    return false;
}

// runs all passes on source.bin and produces session.tdbg
bool buildDebugFile(string& err)
{
    if (!validateProgram("source.bin", err))
        return false;
    int64_t mainOffset = resolveProgram("source.bin", "resolve.bin", err);
    if (mainOffset < 0)
        return false;
    Timeline timeline;
    if (!executeProgram("resolve.bin", mainOffset, timeline, err))
        return false;
    if (!writeTdbg(timeline, "session.tdbg"))
    {
        err = "could not write session.tdbg";
        return false;
    }
    return true;
}

int main(int argc, char* argv[])
{
    (void)argc; (void)argv;
    string err;
    if (!buildDebugFile(err))
    {
        cerr << err << endl;
        return 1;
    }
    cout << "session.tdbg written" << endl;
    return 0;
}
