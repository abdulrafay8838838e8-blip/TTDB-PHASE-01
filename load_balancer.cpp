// ======================= TIME-TRAVEL DEBUGGER - LOAD BALANCER =======================
// Accepts many clients, queues them, and serves them one at a time.
// It only moves bytes (and checks the checksum while doing so).
//   acceptor thread -> acceptLoop      main thread -> dispatcherLoop
#include <arpa/inet.h>
#include <netinet/in.h>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <thread>
#include <chrono>
#include "helper.h"
using namespace std;

const char* SERVER_PATH = "./server";
const int LISTEN_BACKLOG = 16;
const int MAX_PENDING_CLIENTS = 8;
const int STARTUP_MAX_ATTEMPTS = 50;
const int STARTUP_POLL_INTERVAL_MS = 100;
const int CLIENT_WAIT_LIMIT_SEC = 30; // same as the client's timeout

int lbPort = 5000;
string serverHost = "127.0.0.1";
int serverPort = 5001;

// Hand-written linked list queue
template <typename T>
class Queue
{
    struct Node
    {
        T data;
        Node* next;
    };
    Node* front, * rear;
    int count;

public:
    Queue() : front(nullptr), rear(nullptr), count(0) {}
    ~Queue()
    {
        while (!isEmpty())
            dequeue();
    }
    void enqueue(const T& val)
    {
        Node* n = new Node{ val, nullptr };
        if (rear)
            rear->next = n;
        else
            front = n;
        rear = n;
        count++;
    }
    T dequeue() // only call when not empty
    {
        Node* n = front;
        T value = n->data;
        front = n->next;
        if (!front)
            rear = nullptr;
        delete n;
        count--;
        return value;
    }
    bool isEmpty() { return front == nullptr; }
    int size() { return count; }
};

struct ClientInfo
{
    int sock;
    string address;
    int port;
    time_t arrivedAt;
};

Queue<ClientInfo> pendingClients;
mutex queueMutex; // every use of pendingClients happens inside this
volatile sig_atomic_t flag = 1;

int createListenSocket(int port)
{
    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (sock < 0 || bind(sock, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(sock, LISTEN_BACKLOG) != 0)
    {
        perror("load balancer");
        exit(1);
    }
    return sock;
}
int connectToServer(const char* host, int port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1)
        return -1;
    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return -1;
    if (connect(sock, (sockaddr*)&addr, sizeof(addr)) != 0)
    {
        close(sock);
        return -1;
    }
    return sock;
}

// PART 1: WAKING UP THE SERVER IF IT IS DOWN
bool startServer(int port)
{
    string command = string(SERVER_PATH) + " " + to_string(port) + " &";
    return system(command.c_str()) == 0;
}
int connectToServerWithWakeup()
{
    int sock = connectToServer(serverHost.c_str(), serverPort);
    if (sock >= 0)
        return sock;
    if (!startServer(serverPort))
        return -1;
    for (int i = 0; i < STARTUP_MAX_ATTEMPTS; i++)
    {
        this_thread::sleep_for(chrono::milliseconds(STARTUP_POLL_INTERVAL_MS));
        sock = connectToServer(serverHost.c_str(), serverPort);
        if (sock >= 0)
            return sock;
    }
    return -1;
}

// PART 2: PASSING THE SOURCE AND THE REPLY
// Forwards one message. The checksum is passed on only if it is correct,
// so the next receiver rejects a corrupted message.
bool relayStream(int from, int to)
{
    TrailerChecker checker;
    auto forward = [to](const char* data, size_t n) { return sendAll(to, data, n); };
    char buf[IO_BUFFER_SIZE];
    ssize_t got;
    while ((got = recv(from, buf, sizeof(buf), 0)) > 0)
        if (!checker.feed(buf, (size_t)got, forward))
            return false;
    if (got < 0 || !checker.verify())
        return false;
    return sendAll(to, checker.tail, 4);
}
void relayOneClient(ClientInfo& c)
{
    int serverSock = connectToServerWithWakeup();
    if (serverSock < 0)
    {
        sendError(c.sock, "backend server failed to start");
        close(c.sock);
        return;
    }
    setRecvTimeout(c.sock, 5);
    setRecvTimeout(serverSock, 25);
    if (!relayStream(c.sock, serverSock))
        sendError(c.sock, "upload checksum mismatch");
    else
    {
        shutdown(serverSock, SHUT_WR); // tells the server the source is complete
        if (!relayStream(serverSock, c.sock))
            cerr << "bad reply from server for " << c.address << ":" << c.port << endl;
    }
    close(serverSock);
    close(c.sock);
}

// PART 3: THE TWO THREADS
void refuseClient(int sock, const string& message)
{
    sendError(sock, message);
    shutdown(sock, SHUT_WR);
    // read what the client already sent, so close() does not reset the connection
    setRecvTimeout(sock, 1);
    char buf[4096];
    while (recv(sock, buf, sizeof(buf), 0) > 0) {}
    close(sock);
}
void acceptLoop(int listenSock)
{
    while (flag)
    {
        sockaddr_in addr{};
        socklen_t len = sizeof(addr);
        int sock = accept4(listenSock, (sockaddr*)&addr, &len, SOCK_CLOEXEC);
        if (sock < 0)
        {
            perror("accept");
            continue;
        }
        ClientInfo c{ sock, inet_ntoa(addr.sin_addr), ntohs(addr.sin_port), time(nullptr) };
        bool full;
        {
            lock_guard<mutex> lock(queueMutex);
            full = pendingClients.size() >= MAX_PENDING_CLIENTS;
            if (!full)
                pendingClients.enqueue(c);
        }
        if (full)
            refuseClient(sock, "server busy, try again later");
    }
}
void dispatcherLoop()
{
    while (flag)
    {
        ClientInfo c{};
        bool found = false;
        {
            lock_guard<mutex> lock(queueMutex);
            if (!pendingClients.isEmpty())
            {
                c = pendingClients.dequeue();
                found = true;
            }
        }
        if (!found)
            this_thread::sleep_for(chrono::milliseconds(20));
        else if (time(nullptr) - c.arrivedAt > CLIENT_WAIT_LIMIT_SEC)
            close(c.sock); // the client has already given up
        else
            relayOneClient(c);
    }
}
void handler(int sg)
{
    (void)sg;
    flag = 0;
}
int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        cerr << "usage: ./load_balancer <server_ip> <server_port>" << endl;
        return 1;
    }
    serverHost = argv[1];
    serverPort = atoi(argv[2]);
    signal(SIGINT, handler);
    int listenSock = createListenSocket(lbPort);
    cout << "load balancer on port " << lbPort << endl;
    thread(acceptLoop, listenSock).detach();
    dispatcherLoop();
    close(listenSock);
    return 0;
}
