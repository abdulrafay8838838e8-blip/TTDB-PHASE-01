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

int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        cerr << "usage: ./client <lb_ip> <lb_port>" << endl;
        return 1;
    }
    LB_HOST = argv[1];
    LB_PORT = atoi(argv[2]);
    cout << "program to send: " << flush;
    string path, error;
    cin >> path;
    if (!requestDebugFile(path, TDBG_FILE, error))
    {
        cout << error << endl;
        return 1;
    }
    cout << "saved " << TDBG_FILE << endl;
    return 0;
}
