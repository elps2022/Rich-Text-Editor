# Collaborative Rich Text Editor (C + ncurses)

A real-time collaborative text editor written in C with a terminal UI.

## Features (Minimum Requirements)
- Rich text editing (Bold, Italic, Underline, Code)
- Real-time multi-user collaboration (server-authoritative model)
- Authentication (username + SHA-256 password, read/write permissions)
- Live peer cursors shown in editor with colour per user
- Conflict handling via server document lock (mutex)
- Offline editing with merge-on-reconnect (queue flushed via MSG_OFFLINE_OPS)
- Status bar: line/col, word count, char count, line count, format, version

## Architecture

```
collab-editor/
├── protocol.h     Wire message format (header + typed payloads)
├── document.h/c   Gap buffer text engine with per-char format metadata
├── auth.h/c       SHA-256 password hashing, token sessions, users.txt
├── server.c       epoll TCP server, doc mutex, broadcast
├── client.c       ncurses UI, net thread, offline queue
└── Makefile
```

## Build

```bash
# Install dependencies (Debian/Ubuntu)
sudo apt install build-essential libncurses-dev

# Fedora
sudo dnf install gcc ncurses-devel

# Build both
make

# Or individually
make collab-server
make collab-client
```

## Usage

### 1. Start the server
```bash
./collab-server
```
On first run it creates `users.txt` with default users:
- `admin` / `admin`  (read + write)
- `guest` / `guest`  (read only)

### 2. Connect clients
```bash
./collab-client
```
Enter host (default `127.0.0.1`), port (default `9090`), username, password.

### 3. Add users
Edit `users.txt` directly:
```
username:sha256_of_password:rw   # read+write
username:sha256_of_password:r    # read-only
```

Or extend auth.c to add an admin command.

## Keybindings

| Key        | Action                      |
|------------|-----------------------------|
| Arrows     | Move cursor                 |
| Shift+←/→  | Select text                 |
| Ctrl-A     | Select all                  |
| Ctrl-X     | Cut selection               |
| Backspace  | Delete char/selection       |
| Del        | Forward delete              |
| Home / End | Line start / end            |
| PgUp/PgDn  | Page up / down              |
| Enter      | New line                    |
| **Ctrl-B** | Toggle **Bold**             |
| **Ctrl-I** | Toggle *Italic*             |
| **Ctrl-U** | Toggle Underline            |
| **Ctrl-K** | Toggle Code block           |
| **Ctrl-S** | Sync offline queue / save   |
| **Ctrl-Q** | Quit                        |

## Protocol Summary

All messages: `MsgHeader (16 bytes) + payload`

| Type            | Direction        | Purpose                        |
|-----------------|------------------|--------------------------------|
| MSG_AUTH_REQ    | C → S            | Login with username/password   |
| MSG_AUTH_OK     | S → C            | Session token + client_id      |
| MSG_AUTH_FAIL   | S → C            | Bad credentials                |
| MSG_FULL_DOC    | S → C            | Entire document on join        |
| MSG_OP_INSERT   | C ↔ S ↔ all     | Insert text at position        |
| MSG_OP_DELETE   | C ↔ S ↔ all     | Delete bytes at position       |
| MSG_OP_FORMAT   | C ↔ S ↔ all     | Toggle format in range         |
| MSG_CURSOR      | C ↔ S ↔ peers   | Live cursor position           |
| MSG_USER_JOIN   | S → all          | New user connected             |
| MSG_USER_LEAVE  | S → all          | User disconnected              |
| MSG_OFFLINE_OPS | C → S            | Batch of offline edits         |
| MSG_CONFLICT_OK | S → C            | Offline ops accepted           |
| MSG_CONFLICT_REJECT | S → C        | Version mismatch, full doc sent|
| MSG_PING/PONG   | C ↔ S            | Keepalive                      |

## Document Engine

Uses a **gap buffer** for O(1) amortised insert/delete at the cursor.
Each character has a parallel `fmt` byte storing format flags (bitmask):
- `0x01` Bold
- `0x02` Italic  
- `0x04` Underline
- `0x08` Code

Persistence: binary file `[4B version][4B length][text][fmt]`

## Conflict / Offline Model

1. Client goes offline → edits queued locally as `OfflineOp[]`
2. On reconnect → sends `MSG_OFFLINE_OPS` with `base_version`
3. Server checks `base_version == current_version`
   - Match → applies ops in order, broadcasts each, replies `MSG_CONFLICT_OK`
   - Mismatch → replies `MSG_CONFLICT_REJECT` with full current document
     (client's pending ops are discarded; server's version wins)

This is **last-writer-wins** at the document level for offline conflicts.
