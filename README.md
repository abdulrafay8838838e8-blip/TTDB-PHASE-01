# Time-Travel Debugger (TTDB)

## Progress

- [x] Validation and resolve pass (0x0, 0x1); Stack and Timeline fixes; shared helper.h
- [x] Execution pass (0x2): tokenizer, call stack, snapshots
- [x] Serialization (0x3) to session.tdbg; CRC-32 and socket helpers
- [x] Server networking: receive source, reply with .tdbg or error
- [x] Load balancer: queue, accept thread, server wake-up
- [x] Load balancer relay and dispatcher; client upload and download
- [ ] Client: .tdbg reader, commands, printing

## Build (Linux or WSL)

```
g++ -std=c++17 -Wall server.cpp -o server
g++ -std=c++17 -Wall -pthread load_balancer.cpp -o load_balancer
g++ -std=c++17 -Wall client.cpp -o client
```
