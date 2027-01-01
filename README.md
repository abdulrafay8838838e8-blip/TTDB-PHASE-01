# Time-Travel Debugger (TTDB)

## Progress

- [x] Validation and resolve pass (0x0, 0x1); Stack and Timeline fixes; shared helper.h
- [x] Execution pass (0x2): tokenizer, call stack, snapshots
- [x] Serialization (0x3) to session.tdbg; CRC-32 and socket helpers
- [x] Server networking: receive source, reply with .tdbg or error
- [x] Load balancer: queue, accept thread, server wake-up
- [x] Load balancer relay and dispatcher; client upload and download
- [x] Client: .tdbg reader, commands, printing

## Build (Linux or WSL)

```
g++ -std=c++17 -Wall server.cpp -o server
g++ -std=c++17 -Wall -pthread load_balancer.cpp -o load_balancer
g++ -std=c++17 -Wall client.cpp -o client
```

## Run

In one terminal, from the folder that holds `server`:

```
./load_balancer 127.0.0.1 5001
```

In a second terminal:

```
./client 127.0.0.1 5000
ttdb> start demo.cmm
ttdb> next
ttdb> jmp next 3
ttdb> prv
ttdb> quit
```

The load balancer starts the server itself. The server keeps running after Ctrl+C on the load balancer;
stop it with `pkill -x server` (do this after rebuilding, too).

## The C-- language

One instruction per line: `keyword identifier params...`. Keywords are `func`, `func_end`, `call`, `set`, `add`, `sub`, `mul`, `div`.

```
func foo b
set a 10
add b a
func_end
func main
set k 10
call foo k
func_end
```

## Design choices

- resolve.bin: each record is `[offset][size][line]`. The offset is the record's own position, except for `call`, where it is patched to the target function's position. The line text is unchanged.
- Changed parameters are copied back to the caller's variables when the function returns (not during the call).
- A snapshot is taken after every executed instruction. A program is limited to 2000 steps and a stack depth of 64.
- .tdbg: header, then snapshots (only the frames and variables in use; strings are length-prefixed), then one 8-byte offset per step.
- Checksum: CRC-32 over `[status][body]`, sent as the last 4 bytes of every message.
- Phase 2 uses POSIX sockets, so it builds on Linux/WSL, not on native Windows.

## Error cases

| Case | Result |
|---|---|
| Queue full (8 waiting) | "server busy, try again later" |
| Server cannot start | "backend server failed to start" |
| Client waited over 30 s | socket closed, no reply |
| Upload checksum mismatch | error sent to client |
| Reply checksum mismatch | client deletes the download and reports it |
| Bad .tdbg file | "server sent a damaged .tdbg file", old session kept |
| Bad program | the reason is sent to the client |
