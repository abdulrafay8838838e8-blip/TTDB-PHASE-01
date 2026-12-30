# Time-Travel Debugger (TTDB)

## Progress

- [x] Validation and resolve pass (0x0, 0x1); Stack and Timeline fixes; shared helper.h
- [ ] Execution pass (0x2): tokenizer, call stack, snapshots
- [ ] Serialization (0x3) to session.tdbg; CRC-32 and socket helpers
- [ ] Server networking: receive source, reply with .tdbg or error
- [ ] Load balancer: queue, accept thread, server wake-up
- [ ] Load balancer relay and dispatcher; client upload and download
- [ ] Client: .tdbg reader, commands, printing

## Build (Linux or WSL)

```
g++ -std=c++17 -Wall server.cpp -o server
```

## Run

Put a program in `source.bin`, then run `./server`. It writes `session.tdbg`.
