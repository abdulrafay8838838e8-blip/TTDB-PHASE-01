// ======================= TIME-TRAVEL DEBUGGER - CLIENT =======================
// The client only talks to the load balancer. The network is used ONLY by "start".
// next / prv / jmp read the downloaded .tdbg file on the local disk.
//   start -> cmdStart() -> requestDebugFile() (Part A) -> openTdbg() (Part B)
//   next, prv, jmp -> moveBy() -> readSnapshotAt() -> printSnapshot()
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cstdlib>
#include <sstream>
#include <vector>
#include "helper.h"
using namespace std;

const char* PROMPT = "ttdb> ";
const char* TDBG_FILE = "ttdb_last.tdbg";
const int MAX_JUMP = 1000000000;
const int REPLY_TIMEOUT_SEC = 30;

string LB_HOST = "127.0.0.1";
int LB_PORT = 5000;

// PART A: TALKING TO THE LOAD BALANCER
int connectToHost(const char* host, int port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1)
        return -1;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;
    if (connect(sock, (sockaddr*)&addr, sizeof(addr)) != 0)
    {
        close(sock);
        return -1;
    }
    return sock;
}
bool uploadSource(int sock, const char* sourcePath)
{
    // sendFile sends [status 0][bytes][crc]
    bool ok = sendFile(sock, sourcePath);
    shutdown(sock, SHUT_WR); // tells the other side the upload is complete
    return ok;
}
bool receiveResponse(int sock, const char* outTdbgPath, string& outError)
{
    FILE* f = fopen(outTdbgPath, "wb");
    if (!f)
    {
        outError = "cannot create the output file";
        return false;
    }
    TrailerChecker checker;
    int status = -1;
    bool writeFailed = false;
    auto sink = [&](const char* data, size_t n)
    {
        if (status < 0) // first byte of the reply
        {
            status = (unsigned char)data[0];
            data++;
            n--;
        }
        if (status == 0)
            writeFailed |= fwrite(data, 1, n, f) != n;
        else
            outError.append(data, n);
        return true;
    };
    char buf[IO_BUFFER_SIZE];
    ssize_t got;
    while ((got = recv(sock, buf, sizeof(buf), 0)) > 0)
        checker.feed(buf, (size_t)got, sink);
    writeFailed |= fclose(f) != 0;

    if (got < 0)
        outError = "no response (timed out or connection lost)";
    else if (!checker.verify())
        outError = "checksum mismatch, response corrupted";
    else if (writeFailed)
        outError = "could not save the file";
    else if (status == 0)
        return true;
    remove(outTdbgPath);
    return false;
}
bool requestDebugFile(const string& sourcePath, const char* outPath, string& outError)
{
    FILE* test = fopen(sourcePath.c_str(), "rb");
    if (!test)
    {
        outError = "cannot open " + sourcePath;
        return false;
    }
    fclose(test);
    int sock = connectToHost(LB_HOST.c_str(), LB_PORT);
    if (sock < 0)
    {
        outError = "cannot connect to the load balancer";
        return false;
    }
    setRecvTimeout(sock, REPLY_TIMEOUT_SEC);
    uploadSource(sock, sourcePath.c_str()); // even if this fails, an error reply may be waiting
    bool ok = receiveResponse(sock, outPath, outError);
    close(sock);
    return ok;
}

// PART B: READING THE .tdbg FILE
// header | snapshot 0 | snapshot 1 | ... | index (one 8 byte offset per snapshot)
struct TdbgReader
{
    FILE* file = nullptr;
    TTDBHeader header{};
    vector<int64_t> index;
};
struct DebugSession
{
    bool active = false;
    TdbgReader reader;
    int64_t currentStep = 0;
};

void closeTdbg(TdbgReader& r)
{
    if (r.file)
        fclose(r.file);
    r.file = nullptr;
    r.index.clear();
}
bool readInt(FILE* f, int32_t& v)
{
    return fread(&v, sizeof(v), 1, f) == 1;
}
bool readString(FILE* f, string& s)
{
    int32_t size;
    if (!readInt(f, size) || size < 0 || size > MAX_NAME_BYTES)
        return false;
    s.resize((size_t)size);
    return size == 0 || fread(&s[0], 1, (size_t)size, f) == (size_t)size;
}
bool readVariables(FILE* f, Variable vars[], int32_t& count)
{
    if (!readInt(f, count) || count < 0 || count > MAX_VARS_PER_FRAME)
        return false;
    for (int32_t i = 0; i < count; i++)
        if (!readString(f, vars[i].name) || !readInt(f, vars[i].value))
            return false;
    return true;
}
bool openTdbg(const char* path, TdbgReader& r)
{
    r.file = fopen(path, "rb");
    if (!r.file)
        return false;
    TTDBHeader& h = r.header;
    bool ok = fread(h.magic, 1, 4, r.file) == 4 && memcmp(h.magic, "TTDB", 4) == 0
        && readInt(r.file, h.version) && h.version == 1
        && readInt(r.file, h.stepCount) && h.stepCount > 0 && h.stepCount <= 1000000
        && fread(&h.indexOffset, sizeof(int64_t), 1, r.file) == 1 && h.indexOffset > 0
        && fseek(r.file, (long)h.indexOffset, SEEK_SET) == 0;
    if (ok)
    {
        r.index.resize((size_t)h.stepCount);
        ok = fread(r.index.data(), sizeof(int64_t), r.index.size(), r.file) == r.index.size();
    }
    if (!ok)
        closeTdbg(r);
    return ok;
}
// returns a new Snapshot (caller deletes it) or nullptr if the file is damaged
Snapshot* readSnapshotAt(TdbgReader& r, int32_t step)
{
    if (step < 0 || step >= r.header.stepCount || fseek(r.file, (long)r.index[step], SEEK_SET) != 0)
        return nullptr;
    Snapshot* s = new Snapshot();
    bool ok = readInt(r.file, s->stackDepth) && s->stackDepth > 0 && s->stackDepth <= MAX_STACK_DEPTH;
    for (int32_t i = 0; ok && i < s->stackDepth; i++)
    {
        Frame& frame = s->callStack[i];
        ok = readString(r.file, frame.func_name)
            && readVariables(r.file, frame.argv, frame.argc)
            && readInt(r.file, frame.returnLine)
            && readVariables(r.file, frame.locals, frame.localCount);
    }
    if (!ok)
    {
        delete s;
        return nullptr;
    }
    return s;
}

// PART C: THE SESSION IN MEMORY
void initSession(DebugSession& s)
{
    s.active = false;
    s.currentStep = 0;
}
void closeSession(DebugSession& s)
{
    if (s.active)
        closeTdbg(s.reader);
    s.active = false;
}

// PART E: PRINTING
void printVariables(const char* title, const Variable vars[], int32_t count)
{
    cout << "    " << title << ":";
    for (int32_t i = 0; i < count; i++)
        cout << " " << vars[i].name << "=" << vars[i].value;
    cout << (count == 0 ? " (none)" : "") << "\n";
}
void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot& s)
{
    cout << "step " << step + 1 << " of " << totalSteps << "\n";
    for (int32_t i = 0; i < s.stackDepth; i++)
    {
        const Frame& f = s.callStack[i];
        cout << "  [" << i << "] " << f.func_name << "\n";
        printVariables("params", f.argv, f.argc);
        printVariables("locals", f.locals, f.localCount);
    }
}
void printHelp()
{
    cout << "commands:\n"
         << "  start <file>    send a program and load its history\n"
         << "  next / prv      one step forward / back\n"
         << "  jmp next <n>    n steps forward\n"
         << "  jmp prv <n>     n steps back\n"
         << "  help, quit, exit\n";
}

// PART D: THE COMMANDS
bool showCurrent(DebugSession& s)
{
    Snapshot* snap = readSnapshotAt(s.reader, (int32_t)s.currentStep);
    if (!snap)
    {
        cout << "damaged .tdbg file\n";
        return false;
    }
    printSnapshot((int32_t)s.currentStep, s.reader.header.stepCount, *snap);
    delete snap;
    return true;
}
bool moveBy(DebugSession& s, int32_t delta)
{
    if (!s.active)
    {
        cout << "nothing loaded, use start <file> first\n";
        return false;
    }
    int64_t target = s.currentStep + delta;
    if (target < 0 || target >= s.reader.header.stepCount)
    {
        cout << "out of range: at step " << s.currentStep + 1 << " of " << s.reader.header.stepCount << "\n";
        return false;
    }
    s.currentStep = target;
    return showCurrent(s);
}
bool cmdStart(DebugSession& s, const string& sourcePath)
{
    string error;
    // one temporary file per client; the old session stays usable until the new one opens
    string temp = "ttdb_" + to_string(getpid()) + ".tmp";
    const char* TEMP_FILE = temp.c_str();
    if (!requestDebugFile(sourcePath, TEMP_FILE, error))
    {
        cout << error << "\n";
        return false;
    }
    TdbgReader fresh;
    if (!openTdbg(TEMP_FILE, fresh))
    {
        cout << "server sent a damaged .tdbg file\n";
        remove(TEMP_FILE);
        return false;
    }
    closeSession(s);
    rename(TEMP_FILE, TDBG_FILE); // the already open file stays valid after the rename
    s.reader = fresh;
    s.currentStep = 0;
    s.active = true;
    return showCurrent(s);
}
bool cmdNext(DebugSession& s) { return moveBy(s, 1); }
bool cmdPrv(DebugSession& s) { return moveBy(s, -1); }
bool cmdJmpNext(DebugSession& s, int32_t n) { return moveBy(s, n); }
bool cmdJmpPrv(DebugSession& s, int32_t n) { return moveBy(s, -n); }

// PART F: THE LOOP
bool runCommand(DebugSession& s, const string& line, bool& quitRequested)
{
    istringstream in(line);
    vector<string> words;
    for (string w; in >> w;)
        words.push_back(w);
    if (!words.empty() && words[0] == "ttdb")
        words.erase(words.begin());

    size_t n = words.size();
    if (n == 2 && words[0] == "start")
        return cmdStart(s, words[1]);
    if (n == 1 && words[0] == "next")
        return cmdNext(s);
    if (n == 1 && words[0] == "prv")
        return cmdPrv(s);
    if (n == 3 && words[0] == "jmp" && (words[1] == "next" || words[1] == "prv"))
    {
        char* end = nullptr;
        long steps = strtol(words[2].c_str(), &end, 10);
        if (*end == '\0' && steps > 0 && steps <= MAX_JUMP)
            return words[1] == "next" ? cmdJmpNext(s, (int32_t)steps) : cmdJmpPrv(s, (int32_t)steps);
    }
    if (n == 1 && words[0] == "help")
    {
        printHelp();
        return true;
    }
    if (n == 1 && (words[0] == "quit" || words[0] == "exit"))
    {
        quitRequested = true;
        return true;
    }
    cout << "unknown command\n";
    printHelp();
    return false;
}

int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        cerr << "usage: ./client <lb_ip> <lb_port>" << endl;
        return 1;
    }
    LB_HOST = argv[1];
    LB_PORT = atoi(argv[2]);
    DebugSession session;
    initSession(session);
    cout << "Time-Travel Debugger\n";
    printHelp();
    bool quitRequested = false;
    string line;
    while (!quitRequested)
    {
        cout << PROMPT << flush;
        if (!getline(cin, line))
            break;
        if (line.find_first_not_of(" \t\r") != string::npos)
            runCommand(session, line, quitRequested);
    }
    closeSession(session);
    return 0;
}
