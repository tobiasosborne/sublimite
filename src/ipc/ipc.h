#ifndef EDIT_IPC_H
#define EDIT_IPC_H
#include "base/base.h"
#include "os/os.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IPC_MAX_PATHS 128u
#define IPC_PATH_CAP 4096u
#define IPC_MAX_WIRE (1024u * 1024u)
#define IPC_MAX_CLIENTS 32u
/* (G) Most bytes of one activation string (XDG_ACTIVATION_TOKEN /
 * DESKTOP_STARTUP_ID), NUL included. Both are short ids (compositors issue a
 * few dozen characters); 512 leaves an order of magnitude of room. */
#define IPC_ACTIVATION_CAP 512u
/* Limits of one drain call, so a flood of requests cannot stall the UI loop;
 * then the deadline of an incomplete request, the idle time after which a full
 * server may close one, the wait for the lifecycle lock, and the receive
 * buffers. */
#define IPC_DRAIN_BYTES (256u * 1024u)
#define IPC_DRAIN_CALLBACKS 8u
#define IPC_DRAIN_ACCEPTS 8u
#define IPC_REQUEST_DEADLINE_MS 5000u
#define IPC_EVICT_IDLE_MS 500u
#define IPC_LOCK_TIMEOUT_MS 1000u
#define IPC_RX_SMALL_SIZE (64u * 1024u)
#define IPC_RX_SMALL_COUNT 16u
#define IPC_RX_BIG_COUNT 2u

typedef enum ipc_result {
    IPC_OK = 0, IPC_EXISTS, IPC_INVALID, IPC_LIMIT, IPC_IO,
    IPC_PROTOCOL, IPC_TIMEOUT, IPC_BUSY, IPC_REJECTED
} ipc_result;
/* Pointer, descriptor and token arguments, and requests handed to the encoder,
 * are preconditions ASSERTed (os.h). Every ipc_result below reports something
 * input, the environment, the peer or exhaustion caused. */
typedef struct ipc_path { const char *path; uint32_t line, col; } ipc_path;
typedef struct ipc_request {
    ipc_path paths[IPC_MAX_PATHS];
    size_t count;
    const char *cwd;
    const uint8_t *stdin_data;
    size_t stdin_size;
    bool wait, has_stdin, new_instance; /* new_instance is launch-local */
    /* The launcher's XDG_ACTIVATION_TOKEN and DESKTOP_STARTUP_ID (NULL =
     * absent). The running instance uses them to raise its window. */
    const char *activation_token, *startup_id;
} ipc_request;
typedef struct ipc_args {
    ipc_request request;
    base_arena arena;
    /* Launch-local CLI settings, owned by arena, never serialized to a peer. */
    const char *font_family, *font_file;
    const char *font_fallbacks; /* comma-separated chain, verbatim */
} ipc_args;
/* Parse argv[1..], snapshot cwd; owns output until fini. Zero-init out. An
 * existing whole filename wins over suffix parsing. Coordinates are 1-based.
 * Failing parse frees output. '-' is unique; '--' ends option recognition.
 * --font-family / --font-file accept a following value or =VALUE; repeats keep
 * the last value of each flag. Empty values request the embedded face.
 * --font-fallbacks takes a comma-separated chain the same way; empty explicitly
 * requests an empty chain. */
ipc_result ipc_parse_args(int argc, char *const argv[], ipc_args *out);
ipc_result ipc_args_read_stdin(ipc_args *args, int fd);
/* Copy the launcher's activation environment into the request. NULL, empty and
 * unusable values (control characters, spaces, longer than IPC_ACTIVATION_CAP)
 * leave the field absent: a bad environment never fails the handoff. Returns
 * IPC_IO only if the argument arena is exhausted. */
ipc_result ipc_args_set_activation(ipc_args *args, const char *token, const char *startup_id);
void ipc_args_fini(ipc_args *args);

typedef uint64_t ipc_token;
struct ipc_peer;
struct ipc_rx;
typedef struct ipc_server {
    /* Holds the listener and peers; its alarm is the request deadline and its
     * descriptor is ipc_server_fd. */
    os_waitset set;
    os_listener listener; /* closed for an isolated server */
    os_file lock;         /* lifecycle lock leaf; closed for abstract */
    os_dir dir;           /* pinned, verified runtime directory; closed for abstract */
    base_arena arena;
    struct ipc_peer *peers;
    uint64_t next_token;
    char socket_path[108]; /* leaf name inside dir; abstract: empty */
    os_identity socket_id;
    bool owns_path;
    /* Init sets the defaults; tests may lower them. */
    uint32_t request_deadline_ms, evict_idle_ms;
    uint64_t wait_drops;  /* wait clients that vanished before their closed reply */
    uint64_t drain_bytes; /* bytes received by the most recent drain call */
    struct ipc_rx *rx;
} ipc_server;
typedef ipc_result (*ipc_open_callback)(const ipc_request *, ipc_token, void *);
/* Caller-owned, zero-init before init; runtime NULL uses XDG_RUNTIME_DIR, or a
 * Linux abstract socket if unset. IPC_EXISTS means another server won. Endpoint
 * names are built from the build identity EDIT_APP_ID: the filesystem leaf is
 * <app-id>-<uid><display-suffix>.sock inside the verified runtime directory
 * (lock leaf: same stem, .lock), the abstract name is
 * <app-id>-<uid><display-suffix>. If another uid holds the abstract name, the
 * fallback is the same leaf in /run/user/<uid>. No environment variable other
 * than XDG_RUNTIME_DIR changes an endpoint. All server calls belong to the loop
 * thread; fini only after successful init. */

/* CLI endpoints include a lossless, bounded encoding of the selected DISPLAY.
 * Different display strings never share a primary. NULL preserves the general
 * IPC endpoint; overlong display names return IPC_LIMIT before binding/sending.
 * Pass the same display to server and client, including fallback endpoints. */
ipc_result ipc_server_init_display(ipc_server *server, const char *runtime, const char *display);
int ipc_server_fd(const ipc_server *server);
/* Nonblocking; borrowed request is valid only inside callback. Callback OK
 * queues ACK; other result rejects. Retain token for wait; copy desired data.
 * Call drain when ipc_server_fd is readable, and after report_closed. The
 * descriptor is an os_waitset: add it to the loop's root set; drain only polls. */
ipc_result ipc_server_drain(ipc_server *server, ipc_open_callback callback, void *ctx);
ipc_result ipc_server_report_closed(ipc_server *server, ipc_token token);
void ipc_server_fini(ipc_server *server);
/* True while the wait client behind token is still connected and unanswered.
 * The loop MUST sweep its token associations after any drain that raised
 * server->wait_drops and drop entries that are not live (a client that gave
 * up). Live tokens never exceed IPC_MAX_CLIENTS. */
bool ipc_server_token_live(const ipc_server *server, ipc_token token);
/* Server with no endpoint: for --new-instance. It never binds, locks or
 * connects to the shared socket; only adopted wait channels live in it. */
ipc_result ipc_server_init_isolated(ipc_server *server);
/* --wait for a launch that is the UI process (primary or isolated). Before
 * the UI starts, main creates a pair with ipc_launcher_pair and fork()s. The
 * child (UI) adopts adopt_fd and associates the returned token with the
 * initial request; the parent calls ipc_launcher_wait(launcher_fd) and exits
 * with its result once the closed reply arrives (IPC_IO if the UI exits first).
 * Both pair descriptors are nonblocking and close-on-exec. adopt_wait owns its
 * descriptor only on IPC_OK; launcher_wait always consumes its descriptor. */
ipc_result ipc_launcher_pair(int fds[2]);
ipc_result ipc_server_adopt_wait(ipc_server *server, int adopt_fd, ipc_token *token);
ipc_result ipc_launcher_wait(int launcher_fd);
/* Startup-only blocking handoff. timeout_ms bounds connect/send/ACK; -1 means
 * infinite. After ACK, --wait always waits without a deadline. A running
 * instance too old to know the activation strings still opens the files.
 * IPC_EXISTS/new_instance selection is the caller's startup policy. */
ipc_result ipc_client_send_display(const char *runtime, const char *display,
                                   const ipc_request *request, int timeout_ms);
#endif
