/* L5 app: the UI-thread owner of the ordered command FIFO, the buffer index,
 * saves and the session (docs/decisions/wave1-app-spec.md). This header holds
 * the declarations its clusters share. L5 reaches L3 only through plat and
 * render public headers. */
#ifndef APP_APP_H
#define APP_APP_H

#include <stddef.h>
#include <stdint.h>

typedef struct app app;
typedef struct app_buffer app_buffer;
typedef struct app_window app_window;

/* The service whose code a diagnosis carries. */
typedef enum app_origin {
    APP_ORIGIN_NONE = 0,
    APP_ORIGIN_APP,        /* app_err */
    APP_ORIGIN_OS,         /* os_err */
    APP_ORIGIN_FILE,       /* file_err */
    APP_ORIGIN_EDIT,       /* edit_err */
    APP_ORIGIN_JOURNAL,    /* journal_err */
    APP_ORIGIN_PLAT,       /* plat_code */
    APP_ORIGIN_SAVECTL     /* savectl_err */
} app_origin;

typedef enum app_err {
    APP_ERR_NONE = 0,
    APP_ERR_FRAMING,          /* the byte stream is not a sequence of requests */
    APP_ERR_VERB,             /* unknown verb */
    APP_ERR_ARITY,            /* wrong number of fields */
    APP_ERR_RANGE,            /* a number or byte interval out of range */
    APP_ERR_PATH,             /* empty path, NUL in a path, or too long */
    APP_ERR_DUPLICATE_ID,     /* not above every earlier ID */
    APP_ERR_CAPACITY,         /* a bounded resource is full */
    APP_ERR_NO_ACTIVE,        /* no active buffer to address */
    APP_ERR_NO_OWNER,         /* no such buffer */
    APP_ERR_OPENING,          /* the buffer is not open yet */
    APP_ERR_OPEN_FAILED,      /* the open this input was addressed to failed */
    APP_ERR_CLOSING,          /* the buffer or the session is closing */
    APP_ERR_BUSY,             /* an intersecting claim or operation is held */
    APP_ERR_OTHER_DEPENDENT,  /* another buffer needs the displaced generation */
    APP_ERR_UNCLASSIFIED,     /* a dependency could not be classified */
    APP_ERR_UNRESOLVED,       /* recovered bytes await their verified source */
    APP_ERR_NOT_BOUND,        /* SAVE on a buffer without a file */
    APP_ERR_UNSUPPORTED,      /* its bead has not landed */
    APP_ERR_LOCKED,           /* another editor holds the session */
    /* why a draft's text cannot be rebuilt (v2-5ps.md, section 2) */
    APP_ERR_FILE_GONE,        /* the file it changes is missing */
    APP_ERR_FILE_CHANGED,     /* another program changed or replaced it */
    APP_ERR_FILE_TOUCHED,     /* its attributes changed, perhaps its content too */
    APP_ERR_COUNT
} app_err;

typedef struct app_diagnosis {
    app_origin origin;
    int code;             /* origin's own enumerator */
    int native;           /* the os_err behind it, 0 when there is none */
    uint64_t blocker;     /* blocking owner, 0 when there is none */
} app_diagnosis;

typedef enum app_status {
    APP_OK = 0,           /* completed or admitted */
    APP_WAIT,             /* not admitted: retry on the named progress */
    APP_REFUSED           /* final, with its diagnosis */
} app_status;

typedef struct app_result {
    app_status status;
    app_diagnosis why;
} app_result;

#endif
