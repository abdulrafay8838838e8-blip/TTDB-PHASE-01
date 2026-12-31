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
#include <netinet/in.h>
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
// the caller's argument names, kept so changed parameters can be copied back
struct CallInfo
{
    string args[MAX_VARS_PER_FRAME];
};

// splits a line into keyword, identifier and params; returns the count, or -1 if too many
int32_t tokenizeLine(const string& line, Token tokens[], int32_t maxTokens)
{
    int32_t n = 0;
    for (;;)
    {
        string word = wordAt(line, n);
        if (word.empty())
            return n;
        if (n >= maxTokens)
            return -1;
        tokens[n].type = n == 0 ? KEYWORD : n == 1 ? IDENTIFIER : PARAM;
        tokens[n].text = word;
        n++;
    }
}
Snapshot* buildSnapshot(Stack<Frame>& callStack)
{
    Snapshot* s = new Snapshot();
    s->stackDepth = callStack.snapshot_into(s->callStack, MAX_STACK_DEPTH);
    return s;
}
// looks for a variable in a frame: parameters first, then locals
Variable* findVariable(Frame& frame, const string& name)
{
    for (int32_t i = 0; i < frame.argc; i++)
        if (frame.argv[i].name == name)
            return &frame.argv[i];
    for (int32_t i = 0; i < frame.localCount; i++)
        if (frame.locals[i].name == name)
            return &frame.locals[i];
    return nullptr;
}
int32_t toInt(long long v)
{
    if (v < INT32_MIN || v > INT32_MAX)
        throw runtime_error("integer overflow");
    return (int32_t)v;
}
// an operand is either a number or the name of a variable
int32_t valueOf(Frame& frame, const string& text)
{
    char* end = nullptr;
    long long number = strtoll(text.c_str(), &end, 10);
    if (end != text.c_str() && *end == '\0')
        return toInt(number);
    Variable* v = findVariable(frame, text);
    if (!v)
        throw runtime_error("undefined variable: " + text);
    return v->value;
}
void setVariable(Frame& frame, const string& name, int32_t value)
{
    Variable* v = findVariable(frame, name);
    if (v)
    {
        v->value = value;
        return;
    }
    if (frame.localCount >= MAX_VARS_PER_FRAME)
        throw runtime_error("too many local variables in " + frame.func_name);
    frame.locals[frame.localCount++] = { name, value };
}
// reads the FUNC header record of main or a callee and builds its (empty-valued) frame
Frame readFuncHeader(FILE* f, int64_t offset)
{
    string line;
    Token tokens[MAX_TOKENS];
    fseek(f, (long)offset, SEEK_SET);
    readResolveRecord(f, line);
    int32_t n = tokenizeLine(line, tokens, MAX_TOKENS);
    if (n < 2)
        throw runtime_error("bad function header: " + line);
    Frame frame;
    frame.func_name = tokens[1].text;
    frame.argc = n - 2;
    for (int32_t i = 0; i < frame.argc; i++)
        frame.argv[i].name = tokens[i + 2].text;
    return frame;
}
void runLines(FILE* f, int64_t mainOffset, Timeline& timeline)
{
    Stack<Frame> callStack;
    Stack<CallInfo> calls;
    callStack.push(readFuncHeader(f, mainOffset));
    if (callStack.peek().argc != 0)
        throw runtime_error("main cannot take parameters");

    string line;
    Token tokens[MAX_TOKENS];
    for (;;)
    {
        int64_t offset = readResolveRecord(f, line);
        if (offset < 0)
            throw runtime_error("unexpected end of resolve.bin");
        int32_t n = tokenizeLine(line, tokens, MAX_TOKENS);
        if (n < 1)
            throw runtime_error("too many words: " + line);
        const string& op = tokens[0].text;
        bool finished = false;

        if (op == "set" || op == "add" || op == "sub" || op == "mul" || op == "div")
        {
            if (n != 3)
                throw runtime_error("expected 2 operands: " + line);
            Frame& frame = callStack.peek();
            const string& name = tokens[1].text;
            int32_t value = valueOf(frame, tokens[2].text);
            if (op != "set")
            {
                long long left = valueOf(frame, name);
                if (op == "add")
                    value = toInt(left + value);
                else if (op == "sub")
                    value = toInt(left - value);
                else if (op == "mul")
                    value = toInt(left * value);
                else if (value == 0)
                    throw runtime_error("division by zero: " + line);
                else
                    value = toInt(left / value);
            }
            setVariable(frame, name, value);
        }
        else if (op == "call")
        {
            if (callStack.depth() >= MAX_STACK_DEPTH)
                throw runtime_error("stack overflow (recursion too deep)");
            long resume = ftell(f);
            Frame callee = readFuncHeader(f, offset);
            if (n - 2 != callee.argc)
                throw runtime_error("wrong number of arguments: " + line);
            CallInfo info;
            for (int32_t i = 0; i < callee.argc; i++)
            {
                callee.argv[i].value = valueOf(callStack.peek(), tokens[i + 2].text);
                info.args[i] = tokens[i + 2].text;
            }
            callee.returnLine = (int32_t)resume;
            calls.push(info);
            callStack.push(callee);
            fseek(f, (long)offset, SEEK_SET);
            readResolveRecord(f, line); // skip the header, continue with the body
        }
        else if (op == "func_end")
        {
            if (callStack.depth() == 1)
                finished = true; // end of main
            else
            {
                Frame done = callStack.pop();
                CallInfo info = calls.pop();
                Frame& caller = callStack.peek();
                for (int32_t i = 0; i < done.argc; i++)
                {
                    Variable* v = findVariable(caller, info.args[i]);
                    if (v)
                        v->value = done.argv[i].value; // literal arguments have nothing to update
                }
                fseek(f, done.returnLine, SEEK_SET);
            }
        }
        else
            throw runtime_error("unknown instruction: " + line);

        if (timeline.getStepCount() >= MAX_STEPS)
            throw runtime_error("program is too long to record");
        timeline.record(buildSnapshot(callStack));
        if (finished)
            return;
    }
}
bool executeProgram(const char* resolveBinPath, int64_t mainOffset, Timeline& timeline, string& err)
{
    FILE* f = fopen(resolveBinPath, "rb");
    if (!f)
    {
        err = "cannot open resolve.bin";
        return false;
    }
    try
    {
        runLines(f, mainOffset, timeline);
    }
    catch (const runtime_error& e)
    {
        err = e.what();
    }
    fclose(f);
    return err.empty();
}

// PASS 0x3: SERIALIZE TIMELINE
void writeHeader(FILE* f, const TTDBHeader& h)
{
    fwrite(h.magic, 1, 4, f);
    fwrite(&h.version, sizeof(int32_t), 1, f);
    fwrite(&h.stepCount, sizeof(int32_t), 1, f);
    fwrite(&h.indexOffset, sizeof(int64_t), 1, f);
}
void writeInt(FILE* f, int32_t v)
{
    fwrite(&v, sizeof(int32_t), 1, f);
}
// std::string cannot be fwritten as a struct, so write its length and then its bytes
void writeString(FILE* f, const string& s)
{
    writeInt(f, (int32_t)s.size());
    fwrite(s.data(), 1, s.size(), f);
}
void writeVariables(FILE* f, const Variable vars[], int32_t count)
{
    writeInt(f, count);
    for (int32_t i = 0; i < count; i++)
    {
        writeString(f, vars[i].name);
        writeInt(f, vars[i].value);
    }
}
// only the frames and variables in use are written, which keeps the file small
void writeSnapshot(FILE* f, const Snapshot& s)
{
    writeInt(f, s.stackDepth);
    for (int32_t i = 0; i < s.stackDepth; i++)
    {
        const Frame& frame = s.callStack[i];
        writeString(f, frame.func_name);
        writeVariables(f, frame.argv, frame.argc);
        writeInt(f, frame.returnLine);
        writeVariables(f, frame.locals, frame.localCount);
    }
}
bool writeTdbg(Timeline& timeline, const char* tdbgPath)
{
    FILE* f = fopen(tdbgPath, "wb");
    if (!f)
        return false;
    TTDBHeader h{ { 'T', 'T', 'D', 'B' }, 1, timeline.getStepCount(), 0 };
    writeHeader(f, h); // placeholder, rewritten once indexOffset is known

    int64_t* index = new int64_t[h.stepCount];
    int32_t step = 0;
    for (TimelineNode* n = timeline.begin(); n != nullptr; n = n->next)
    {
        index[step++] = (int64_t)ftell(f);
        writeSnapshot(f, *n->data);
    }
    h.indexOffset = (int64_t)ftell(f);
    fwrite(index, sizeof(int64_t), h.stepCount, f);
    delete[] index;

    fseek(f, 0, SEEK_SET);
    writeHeader(f, h);
    bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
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

// STAGE 0: RECEIVE  [status 0][source][crc]
bool receiveSource(int sock, const char* sourcePath, string& err)
{
    FILE* f = fopen(sourcePath, "wb");
    if (!f)
    {
        err = "server cannot create source.bin";
        return false;
    }
    TrailerChecker checker;
    bool first = true;
    uint64_t total = 0;
    auto sink = [&](const char* data, size_t n)
    {
        if (first) // drop the status byte
        {
            first = false;
            data++;
            n--;
        }
        total += n;
        if (total <= MAX_SOURCE_BYTES) // keep draining, but stop writing
            fwrite(data, 1, n, f);
        return true;
    };
    char buf[IO_BUFFER_SIZE];
    ssize_t got;
    while ((got = recv(sock, buf, sizeof(buf), 0)) > 0)
        checker.feed(buf, (size_t)got, sink);
    fclose(f);

    if (got < 0)
        err = "upload timed out or failed";
    else if (!checker.verify())
        err = "upload checksum mismatch";
    else if (total > MAX_SOURCE_BYTES)
        err = "source file is too large";
    return err.empty();
}
void serveClient(int sock)
{
    setRecvTimeout(sock, SOCKET_TIMEOUT_SEC);
    string err;
    if (receiveSource(sock, "source.bin", err) && buildDebugFile(err))
        sendFile(sock, "session.tdbg");
    else
        sendError(sock, err);
}

int main(int argc, char* argv[])
{
    if (argc != 2)
    {
        cerr << "usage: ./server <port>" << endl;
        return 1;
    }
    int listenSock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int yes = 1;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)atoi(argv[1]));
    if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(listenSock, 16) != 0)
    {
        perror("server");
        return 1;
    }
    while (true)
    {
        int client = accept4(listenSock, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0)
            continue;
        serveClient(client);
        close(client);
    }
}
