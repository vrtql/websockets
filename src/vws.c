#include <time.h>
#include <ctype.h>
#include <errno.h>

#if defined(__linux__) || defined(__bsd__) || defined(__sunos__)
#include <unistd.h>
#include <pthread.h>
#endif

#if defined(__windows__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <assert.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>

#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

#include "vws.h"

//------------------------------------------------------------------------------
// Utility functions
//------------------------------------------------------------------------------

// printf-style format checking for the variadic functions below. It tells the
// compiler that their format argument is a printf format, so the format
// (with its arguments) is checked at the callers instead of being
// a "format string is not a string literal" (-Wformat-nonliteral) in the body.
// Compile-time only: no code changes. Not in vws.h, so the public API is the
// same.
#if defined(__GNUC__) || defined(__clang__)
#define VWS_FORMAT_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define VWS_FORMAT_PRINTF(fmt, args)
#endif

// Function to handle the submission of an error by default
static int vws_error_default_submit(int code, cstr message, ...)
    VWS_FORMAT_PRINTF(2, 3);

// Function to clear an error by default
static void vws_error_clear_default();

// Function to process an error by default
static int vws_error_default_process(int code, cstr message);

//------------------------------------------------------------------------------
// Tracing
//------------------------------------------------------------------------------

// Color codes for log message highlighting
#define ANSI_COLOR_RESET   "\x1b[0m"
#define ANSI_COLOR_RED     "\x1b[31m"
#define ANSI_COLOR_GREEN   "\x1b[32m"
#define ANSI_COLOR_YELLOW  "\x1b[33m"
#define ANSI_COLOR_BLUE    "\x1b[34m"
#define ANSI_COLOR_MAGENTA "\x1b[35m"
#define ANSI_COLOR_CYAN    "\x1b[36m"
#define ANSI_COLOR_WHITE   "\x1b[37m"

#ifdef __windows__
// Windows Mutex for thread-safe logging
HANDLE log_mutex;

// [vws V4] log_mutex was declared but never created anywhere -- a HANDLE has
// no static initializer -- so WaitForSingleObject(NULL) failed and EVERY
// Windows trace took the error path. Create it lazily with a race-safe
// publish: the loser of the interlocked exchange closes its duplicate. Both
// lock sites (vws_trace_lock and vws_trace's inline lock) resolve the handle
// through this helper. (Windows arm is parked/untested; fix confined to the
// #ifdef.)
static HANDLE log_mutex_get(void)
{
    if (log_mutex == NULL)
    {
        HANDLE m = CreateMutex(NULL, FALSE, NULL);

        if (InterlockedCompareExchangePointer((PVOID*)&log_mutex, m, NULL)
            != NULL)
        {
            CloseHandle(m);
        }
    }

    return log_mutex;
}
#else
// POSIX Mutex for thread-safe logging
pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

typedef struct
{
    const char* color;
    const char* level;
} log_level_info;

const log_level_info log_level_infos[VL_LEVEL_COUNT] =
{
    { ANSI_COLOR_WHITE,   "DEBG" },
    { ANSI_COLOR_BLUE,    "INFO" },
    { ANSI_COLOR_MAGENTA, "WARN" },
    { ANSI_COLOR_RED,     "CRIT" }
};

#if !defined(__windows__)
static void unlock_mutex(void* arg)
{
    pthread_mutex_unlock((pthread_mutex_t*)arg);
}
#endif

void vws_trace_lock()
{
#if defined(__windows__)

    DWORD tid = GetCurrentThreadId();

    // Windows implementation using Windows API for thread synchronization
    // [vws V4] resolve through the lazy-init helper.
    if (WaitForSingleObject(log_mutex_get(), INFINITE) != WAIT_OBJECT_0)
    {
        vws_error_default_submit(VE_SYS, "WaitForSingleObject failed");
        return;
    }

#else

    if (pthread_mutex_lock(&log_mutex) != 0)
    {
        vws_error_default_submit(VE_SYS, "pthread_mutex_lock failed");
        return;
    }

#endif
}

void vws_trace_unlock()
{
#if defined(__windows__)

    // Windows implementation using Windows API for thread synchronization
    if (!ReleaseMutex(log_mutex))
    {
        vws_error_default_submit(VE_SYS, "ReleaseMutex failed");
    }

#else

    if (pthread_mutex_unlock(&log_mutex) != 0)
    {
        vws_error_default_submit(VE_SYS, "pthread_mutex_unlock failed");
    }

#endif
}

VWS_FORMAT_PRINTF(2, 3)
void vws_trace(vws_log_level_t level, const char* format, ...)
{
    if (level < 0 || level >= VL_LEVEL_COUNT)
    {
        vws_error_default_submit(VE_WARN, "Invalid log level");
        return;
    }

    time_t raw_time;
    struct tm time_info;
    char stamp[20];

    time(&raw_time);

#ifdef __windows__
    // Windows implementation using localtime_s
    if (localtime_s(&time_info, &raw_time) != 0)
    {
        vws_error_default_submit(VE_SYS, "localtime_s failed");
        return;
    }
#else
    // Non-Windows implementation using localtime_r
    if (localtime_r(&raw_time, &time_info) == NULL)
    {
        vws_error_default_submit(VE_SYS, "localtime_r failed");
        return;
    }
#endif

    if (strftime(stamp, sizeof(stamp), "%H:%M:%S", &time_info) == 0)
    {
        vws_error_default_submit(VE_SYS, "strftime returned 0");
        return;
    }

    const char* color_code = log_level_infos[level].color;
    const char* level_name = log_level_infos[level].level;

#if defined(__windows__)

    DWORD tid = GetCurrentThreadId();

    // Windows implementation using Windows API for thread synchronization
    // [vws V4] resolve through the lazy-init helper.
    if (WaitForSingleObject(log_mutex_get(), INFINITE) != WAIT_OBJECT_0)
    {
        vws_error_default_submit(VE_SYS, "WaitForSingleObject failed");
        return;
    }

#else

    pthread_t tid = pthread_self();

    if (pthread_mutex_lock(&log_mutex) != 0)
    {
        vws_error_default_submit(VE_SYS, "pthread_mutex_lock failed");
        return;
    }

    pthread_cleanup_push(unlock_mutex, &log_mutex);

#endif

    fprintf(stderr, "%s%s.000 %#010lx [%s]%s ",
            color_code,
            stamp,
#if defined(__windows__)
            tid,
#else
            (unsigned long)tid,
#endif
            level_name,
            ANSI_COLOR_RESET);

    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);

    fprintf(stderr, "\n");
    fflush(stderr);

#if defined(__windows__)

    // Windows implementation using Windows API for thread synchronization
    if (!ReleaseMutex(log_mutex))
    {
        vws_error_default_submit(VE_SYS, "ReleaseMutex failed");
    }

#else

    pthread_cleanup_pop(1);

#endif
}

//------------------------------------------------------------------------------
// Memory allocation
//------------------------------------------------------------------------------

void* vws_malloc(size_t size)
{
    void* ptr = malloc(size);

    if (ptr == NULL)
    {
        return vws.malloc_error(size);
    }

    return ptr;
}

void* vws_malloc_error(size_t size)
{
    (void)size;

    // Fail-fast on OOM: vws.malloc's callers across the library
    // dereference the result WITHOUT a null-check (the WebSocket frame decoder
    // vws_deserialize, vws_http_msg_new, url_parse, the vws_buffer growth path,
    // ...), so returning NULL here turned an allocation failure into a NULL
    // dereference crash at the call site. Abort deterministically instead. The
    // message is written with a direct fputs (NOT vws.error, whose default
    // handler itself malloc's a format buffer that would fail under this same
    // OOM). A caller that genuinely needs graceful degradation can still install
    // its own vws.malloc_error callback; the DEFAULT is fail-fast.
    fputs("vws: fatal: out of memory (allocation failed)\n", stderr);
    abort();
}

void vws_free(void* data)
{
    free(data);
}

void* vws_calloc(size_t nmemb, size_t size)
{
    void* ptr = calloc(nmemb, size);

    if (ptr == NULL)
    {
        return vws.calloc_error(nmemb, size);
    }

    return ptr;
}

void* vws_calloc_error(size_t nmemb, size_t size)
{
    (void)nmemb;
    (void)size;

    // Fail-fast on OOM — see vws_malloc_error. Callers deref
    // vws.calloc's result without a null-check; abort rather than return NULL.
    fputs("vws: fatal: out of memory (allocation failed)\n", stderr);
    abort();
}

void* vws_realloc(void* ptr, size_t size)
{
    ptr = realloc(ptr, size);

    if (ptr == NULL)
    {
        return vws.realloc_error(ptr, size);
    }

    return ptr;
}

void* vws_realloc_error(void* ptr, size_t size)
{
    (void)ptr;
    (void)size;

    // Fail-fast on OOM — see vws_malloc_error. vws_buffer_append
    // (and other callers) deref/write through vws.realloc's result without a
    // null-check; abort rather than return NULL.
    fputs("vws: fatal: out of memory (allocation failed)\n", stderr);
    abort();
}

void* vws_strdup(cstr ptr)
{
    ptr = strdup(ptr);

    if (ptr == NULL)
    {
        return vws.strdup_error(ptr);
    }

    return ptr;
}

void* vws_strdup_error(cstr ptr)
{
    (void)ptr;

    // Fail-fast on OOM — see vws_malloc_error. Abort rather
    // than return NULL (callers of vws.strdup deref the result unchecked).
    fputs("vws: fatal: out of memory (allocation failed)\n", stderr);
    abort();
}

//------------------------------------------------------------------------------
// Error handling
//------------------------------------------------------------------------------

// Sets the last error for the current thread
void vws_set_error(vws_error_code_t code, const char* message)
{
    if (vws.e.text != NULL)
    {
        vws.free(vws.e.text);
        vws.e.text = NULL;
    }

    vws.e.code = code;

    if (message != NULL)
    {
        vws.e.text = strdup(message);
    }
}

// Get the error value for the current thread
vws_error_value vws_get_error()
{
    return vws.e;
}

int vws_error_default_submit(int code, cstr format, ...)
{
    // [vws V-3] Robustness on the error-report path itself. A NULL format makes
    // vsnprintf UB; a length<0 is an encoding error; and the format buffer's
    // malloc was UNCHECKED -- so an error reported while already out of memory
    // would vsnprintf into a NULL buffer and crash. Degrade to a static message
    // (no allocation) on any of these, so the error path can never itself crash.
    if (format == NULL)
    {
        vws_set_error(code, "error");
        vws.process_error(code, "error");

        return 0;
    }

    va_list args, args_copy;
    va_start(args, format);

    va_copy(args_copy, args);

    // Determine the length of the formatted string
    int length = vsnprintf(NULL, 0, format, args_copy);

    va_end(args_copy);  // End args_copy. We're done with it now.

    // Allocate a buffer for the formatted string (plain malloc, NOT vws.malloc:
    // the error path must not recurse into the allocator's fail-fast abort).
    char* buffer = (length >= 0) ? malloc(length + 1) : NULL;

    if (buffer == NULL)
    {
        va_end(args);

        cstr fallback = (length < 0) ? "error (format failed)"
                                     : "error (out of memory)";
        vws_set_error(code, fallback);
        vws.process_error(code, fallback);

        return 0;
    }

    // Format the string into the buffer
    vsnprintf(buffer, length + 1, format, args);

    // Set
    vws_set_error(code, buffer);

    // Process
    vws.process_error(code, buffer);

    // Cleanup
    vws.free(buffer);
    va_end(args);

    return 0;
}

int vws_error_default_process(int code, cstr message)
{
    if (vws.tracelevel >= 1)
    {
        switch (code)
        {
            case VE_WARN:
            {
                vws.trace(VL_WARN, "%s", message);
                break;
            }

            case VE_TIMEOUT:
            {
                vws.trace(VL_WARN, "timeout: %s", message);
                break;
            }

            case VE_SOCKET:
            {
                vws.trace(VL_WARN, "disconnect: %s", message);
                break;
            }

            case VE_SYS:
            case VE_RT:
            {
                // [vws V-1] two conversions (%i %s) require two args; the missing
                // `code` made %s read a nonexistent vararg (UB, crash-capable) --
                // reached on every traced VE_RT (routine malformed-message error).
                vws.trace(VL_INFO, "error %i: %s", code, message);
                break;
            }

            case VE_MEM:
            case VE_FATAL:
            {
                vws.trace(VL_ERROR, "fatal %i: %s", code, message);
                break;
            }

            default:
            {
                vws.trace(VL_INFO, "no error");
            }
        }
    }

    switch (code)
    {
        case VE_MEM:
        {
            break;
        }

        case VE_FATAL:
        {
            exit(1);
        }

        default:
        {
            if (message != NULL)
            {

            }
        }
    }

    return 0;
}

void vws_error_clear_default()
{
    vws_set_error(VE_SUCCESS, NULL);
}

void vws_error_success_default()
{
    vws_set_error(VE_SUCCESS, NULL);
}

// Global SSL context
SSL_CTX* vws_ssl_ctx = NULL;

// Initialization of the vrtql environment. The environment is initialized with
// default error handling functions and the trace flag is turned off
__thread vws_env vws =
{
    .malloc        = vws_malloc,
    .malloc_error  = vws_malloc_error,
    .calloc        = vws_calloc,
    .calloc_error  = vws_calloc_error,
    .realloc       = vws_realloc,
    .realloc_error = vws_realloc_error,
    .strdup        = vws_strdup,
    .strdup_error  = vws_strdup_error,
    .free          = vws_free,
    .error         = vws_error_default_submit,
    .process_error = vws_error_default_process,
    .clear_error   = vws_error_clear_default,
    .success       = vws_error_success_default,
    .e             = {.code=VE_SUCCESS, .text=NULL},
    .trace         = vws_trace,
    .tracelevel    = 0,
    .state         = 0
};

void vws_cleanup()
{
    if (vws.e.text != NULL)
    {
        free(vws.e.text);

        // Null after free: vws_set_error frees vws.e.text before each strdup, so
        // a non-null dangling pointer here would be a double-free if the thread
        // sets another error after cleanup. Nulling makes vws_cleanup safe to
        // call from a thread that continues running (e.g. the main thread).
        vws.e.text = NULL;
    }
}

//------------------------------------------------------------------------------
// Buffer
//------------------------------------------------------------------------------

vws_buffer* vws_buffer_new()
{
    vws_buffer* buffer = vws.malloc(sizeof(vws_buffer));

    buffer->data      = NULL;
    buffer->allocated = 0;
    buffer->size      = 0;

    return buffer;
}

void vws_buffer_clear(vws_buffer* buffer)
{
    if (buffer != NULL)
    {
        if (buffer->data != NULL)
        {
            vws.free(buffer->data);
        }

        buffer->data      = NULL;
        buffer->allocated = 0;
        buffer->size      = 0;
    }
}

void vws_buffer_free(vws_buffer* buffer)
{
    if (buffer != NULL)
    {
        vws_buffer_clear(buffer);
        vws.free(buffer);
    }
}

VWS_FORMAT_PRINTF(2, 3)
void vws_buffer_printf(vws_buffer* buffer, cstr format, ...)
{
    va_list args, args_copy;
    va_start(args, format);

    va_copy(args_copy, args);

    // Determine the length of the formatted string
    int length = vsnprintf(NULL, 0, format, args_copy);

    va_end(args_copy);

    // [vws V2] vsnprintf returns a NEGATIVE length on an encoding error; the
    // old unchecked path then called malloc(length + 1) == malloc(0) and
    // appended with a huge (size_t)-1 -- a wild memcpy. Bail on error instead.
    if (length < 0)
    {
        va_end(args);
        return;
    }

    // Allocate a buffer for the formatted string. [vws V2] vws.malloc, not raw
    // malloc: the allocator policy (fail-fast + pluggable handler) applies here
    // like every other allocation; the raw call also went unchecked.
    char* data = (char*)vws.malloc((size_t)length + 1);

    // Format the string into the buffer
    vsnprintf(data, length + 1, format, args);

    vws_buffer_append(buffer, (ucstr)data, length);

    // Cleanup
    vws.free(data);
    va_end(args);
}

void vws_buffer_append(vws_buffer* buffer, ucstr data, size_t size)
{
    // Appending nothing changes nothing. Return before the copy: an empty
    // buffer has no storage yet (data is NULL), and neither NULL + 0 nor a
    // NULL memcpy destination is allowed, even for a zero count.
    if (buffer == NULL || data == NULL || size == 0)
    {
        return;
    }

    // [vws V1] Guard the size sum against size_t wrap BEFORE any growth math:
    // a wrapped total_size passes the allocated check below and the memcpy
    // then writes far past the buffer. Unreachable under the current message
    // caps; fail fast like the allocator policy rather than corrupt.
    if (size > SIZE_MAX - buffer->size)
    {
        fputs("vws: fatal: buffer size overflow in vws_buffer_append\n",
              stderr);
        abort();
    }

    size_t total_size = buffer->size + size;

    if (total_size > buffer->allocated)
    {
        // [vws V1] Integer 1.5x growth (was `total_size * 1.5` through double:
        // precision loss above 2^53). Clamp to the exact total on wrap of the
        // grow term so the allocation is always >= total_size.
        size_t grown = total_size + (total_size >> 1);

        buffer->allocated = (grown < total_size) ? total_size : grown;

        ucstr mem;
        if (buffer->data == NULL)
        {
            mem = (ucstr)vws.malloc(buffer->allocated);
        }
        else
        {
            mem = (ucstr)vws.realloc(buffer->data, buffer->allocated);
        }

        buffer->data = mem;
    }

    memcpy(buffer->data + buffer->size, data, size);
    buffer->size = total_size;
}

void vws_buffer_drain(vws_buffer* buffer, size_t size)
{
    if (buffer == NULL || buffer->data == NULL)
    {
        return;
    }

    if (size >= buffer->size)
    {
        // When size >= buffer->size, clear the whole buffer
        vws_buffer_clear(buffer);
    }
    else
    {
        memmove(buffer->data, buffer->data + size, buffer->size - size);
        buffer->size -= size;
        buffer->data[buffer->size] = 0;
    }
}

//------------------------------------------------------------------------------
// Hashtable
//------------------------------------------------------------------------------

cstr vws_map_get(struct sc_map_str* map, cstr key)
{
    // See if we have an existing entry
    cstr v = sc_map_get_str(map, key);

    if (sc_map_found(map) == false)
    {
        return NULL;
    }

    return v;
}

void vws_map_set(struct sc_map_str* map, cstr key, cstr value)
{
    sc_map_get_str(map, key);

    if (sc_map_found(map) == true)
    {
        // We have an existing entry
        vws_map_remove(map, key);
    }

    // [vws V7] vws.strdup, not raw strdup: an unchecked strdup NULL (OOM)
    // stored a NULL key/value into the map and a later strcmp crashed on it;
    // vws.strdup carries the fail-fast allocator policy.
    sc_map_put_str(map, vws.strdup(key), vws.strdup(value));
}

void vws_map_remove(struct sc_map_str* map, cstr key)
{
    // See if we have an existing entry
    cstr v = sc_map_get_str(map, key);

    if (sc_map_found(map) == true)
    {
        // [vws V-5] Free the stored strdup'd KEY as well as the value. sc_map's
        // del returns only the value and neither exposes nor frees the key
        // pointer it holds (the same copy vws_map_clear frees in its foreach),
        // so a bare del leaked one key copy per remove. Locate the stored key
        // (same access path as clear), then del, then free both.
        cstr stored_key = NULL;
        cstr k; cstr vv;
        sc_map_foreach(map, k, vv)
        {
            (void)vv;
            if (strcmp(k, key) == 0)
            {
                stored_key = k;
                break;
            }
        }

        vws.free(v);
        sc_map_del_str(map, key);
        vws.free((void*)stored_key);

        return;
    }

    sc_map_del_str(map, key);
}

void vws_map_clear(struct sc_map_str* map)
{
    cstr key; cstr value;
    sc_map_foreach(map, key, value)
    {
        vws.free(key);
        vws.free(value);
    }

    sc_map_clear_str(map);
}

//------------------------------------------------------------------------------
// Key/value store
//------------------------------------------------------------------------------

int vws_kvs_cs_comp(const void* a, const void* b)
{
    return strcmp(((vws_kvp*)a)->key, ((vws_kvp*)b)->key);
}

int vws_kvs_ci_comp(const void* a, const void* b)
{
    return strcasecmp(((vws_kvp*)a)->key, ((vws_kvp*)b)->key);
}

vws_kvs* vws_kvs_new(size_t size, bool case_sensitive)
{
    // [vws V3] size == 0 would make the doubling growth in vws_kvs_set stay 0
    // forever and the first array[0] write overflow a zero-sized allocation;
    // clamp to a real minimum capacity.
    if (size == 0)
    {
        size = 1;
    }

    // [vws V3] vws.malloc (fail-fast + pluggable), not raw unchecked malloc --
    // allocator policy consistency with the rest of the library.
    vws_kvs* m = (vws_kvs*)vws.malloc(sizeof(vws_kvs));

    if (m)
    {
        m->array = (vws_kvp*)vws.malloc(size * sizeof(vws_kvp));
        m->used  = 0;
        m->size  = size;

        if (case_sensitive == true)
        {
            m->cmp = vws_kvs_cs_comp;
        }
        else
        {
            m->cmp = vws_kvs_ci_comp;
        }
    }

    return m;
}

void vws_kvs_clear(vws_kvs* m)
{
    for (size_t i = 0; i < m->used; i++)
    {
        free((void*)m->array[i].key); // Free copied key
        free(m->array[i].value.data); // Free copied data
    }

    m->used = 0;
}

void vws_kvs_free(vws_kvs* m)
{
    vws_kvs_clear(m);

    free(m->array);
    free(m);
}

size_t vws_kvs_size(vws_kvs* m)
{
    return m->used;
}

void vws_kvs_set(vws_kvs* m, const char* key, void* data, size_t size)
{
    // The map is single-valued (get/remove use bsearch), so an existing key
    // must be replaced in place rather than appended. Appending a duplicate
    // left get() returning an arbitrary entry and remove()/clear() deleting
    // only one, so a re-set key could not be cleared. Replace here.
    vws_value* existing = vws_kvs_get(m, key);
    if (existing != NULL)
    {
        void* data_copy = malloc(size);
        memcpy(data_copy, data, size);
        free(existing->data);
        existing->data = data_copy;
        existing->size = size;
        return;
    }

    if (m->used == m->size)
    {
        m->size *= 2;
        m->array = (vws_kvp*)realloc(m->array, m->size * sizeof(vws_kvp));
    }

    // Copy the key
    char* key_copy = strdup(key);

    // Copy the data
    void* data_copy = malloc(size);
    memcpy(data_copy, data, size);

    vws_kvp kvp = {key_copy, {data_copy, size}};

    size_t i;
    for (i = m->used; i > 0 && m->cmp(&kvp, &m->array[i-1]) < 0; i--)
    {
        m->array[i] = m->array[i - 1];
    }

    m->array[i] = kvp;
    m->used++;
}

vws_value* vws_kvs_get(vws_kvs* m, const char* key)
{
    vws_kvp kvp = {key, {NULL, 0}};
    vws_kvp* result  = bsearch( &kvp,
                                m->array,
                                m->used,
                                sizeof(m->array[0]),
                                m->cmp );

    if (result != NULL)
    {
        return &result->value;
    }

    return NULL;
}

void vws_kvs_set_cstring(vws_kvs* m, const char* key, const char* value)
{
    vws_kvs_set(m, key, (void*)value, strlen(value) + 1);
}

const char* vws_kvs_get_cstring(vws_kvs* m, const char* key)
{
    vws_value* value = vws_kvs_get(m, key);

    if (value != NULL)
    {
        return (const char*)value->data;
    }

    return NULL;
}

int vws_kvs_remove(vws_kvs* m, const char* key)
{
    vws_kvp kvp     = {key, {NULL, 0}};
    vws_kvp* result = bsearch( &kvp,
                               m->array,
                               m->used,
                               sizeof(m->array[0]),
                               m->cmp );

    if (result != NULL)
    {
        size_t index = result - m->array;

        // Free the copied key and data
        free((void*)m->array[index].key);
        free(m->array[index].value.data);

        // Shift elements to maintain order
        if (index < m->used - 1)
        {
            memmove( &m->array[index],
                     &m->array[index + 1],
                     (m->used - index - 1) * sizeof(vws_kvp) );
        }

        m->used--;

        // Key was found and removed
        return 1;
    }

    // Key not found
    return 0;
}

//------------------------------------------------------------------------------
// UUID
//------------------------------------------------------------------------------

char* vws_generate_uuid()
{
    unsigned char uuid[16];

    if (RAND_bytes(uuid, sizeof(uuid)) != 1)
    {
        return NULL;
    }

    // Set the version (4) and variant bits
    uuid[6] = (uuid[6] & 0x0F) | 0x40;
    uuid[8] = (uuid[8] & 0x3F) | 0x80;

    // Format the UUID as a string
    char* encoded_uuid = vws_base64_encode(uuid, sizeof(uuid));

    if (encoded_uuid == NULL)
    {
        return NULL;
    }

    // Remove padding characters and dashes
    size_t encoded_uuid_length = strlen(encoded_uuid);
    for (size_t i = 0; i < encoded_uuid_length; i++)
    {
        if ( encoded_uuid[i] == '='  ||
             encoded_uuid[i] == '\n' ||
             encoded_uuid[i] == '\r' ||
             encoded_uuid[i] == '-'   )
        {
            encoded_uuid[i] = '_';
        }
    }

    return encoded_uuid;
}

//------------------------------------------------------------------------------
// Base 64
//------------------------------------------------------------------------------

char* vws_base64_encode(const unsigned char* data, size_t length)
{
    BIO* bio    = BIO_new(BIO_s_mem());
    BIO* base64 = BIO_new(BIO_f_base64());

    // Either allocation can fail: return NULL, the error value the callers
    // already check. BIO_free(NULL) is a no-op.
    if (bio == NULL || base64 == NULL)
    {
        BIO_free(bio);
        BIO_free(base64);
        return NULL;
    }

    BIO_set_flags(base64, BIO_FLAGS_BASE64_NO_NL);
    BIO_push(base64, bio);
    BIO_write(base64, data, length);
    BIO_flush(base64);

    BUF_MEM* ptr;
    BIO_get_mem_ptr(base64, &ptr);
    size_t output_length = ptr->length;
    char* encoded_data   = (char*)vws.malloc(output_length + 1);

    memcpy(encoded_data, ptr->data, output_length);
    encoded_data[output_length] = '\0';

    BIO_free_all(base64);

    return encoded_data;
}

unsigned char* vws_base64_decode(const char* data, size_t* size)
{
    BIO* bio    = BIO_new_mem_buf(data, -1);
    BIO* base64 = BIO_new(BIO_f_base64());

    // Either allocation can fail: return NULL with size 0, checked before the
    // output buffer is allocated. BIO_free(NULL) is a no-op.
    if (bio == NULL || base64 == NULL)
    {
        BIO_free(bio);
        BIO_free(base64);
        *size = 0;
        return NULL;
    }

    BIO_set_flags(base64, BIO_FLAGS_BASE64_NO_NL);
    BIO_push(base64, bio);

    // Determine the size of the decoded data
    size_t encoded_length = strlen(data);
    size_t decoded_length = (encoded_length * 3) / 4;  // Rough estimate
    unsigned char* decoded_data = (unsigned char*)vws.malloc(decoded_length);

    // Decode the base64 data. [vws V-5] BIO_read returns int; a negative error
    // return stored straight into the size_t *size would wrap to SIZE_MAX -- a
    // huge bogus length the caller then reads/copies against. Clamp <=0 to 0.
    int n = BIO_read(base64, decoded_data, (int)encoded_length);
    *size = (n > 0) ? (size_t)n : 0;

    BIO_free_all(base64);

    return decoded_data;
}

//------------------------------------------------------------------------------
// Utilities
//------------------------------------------------------------------------------

/**
 * @brief Sleeps for the specified number of milliseconds.
 *
 * This function provides a platform-independent way to sleep for a specific
 * duration in milliseconds. The behavior is similar to the standard `sleep`
 * function, but with millisecond precision.
 *
 * @param ms The number of milliseconds to sleep.
 *
 * @note This function may not be available on all platforms. Make sure to
 *       include the necessary headers and handle any compilation errors or
 *       warnings specific to your environment.
 */
void vws_msleep(unsigned int ms)
{
#if defined(__windows__) || defined(_WIN64)

    Sleep(ms);

#elif defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    // [vws V5] nanosleep on every POSIX platform (formerly the __sunos__ arm
    // only): usleep(ms * 1000) wrapped the unsigned multiply for ms > ~4.29M,
    // and POSIX allows usleep to fail outright for arguments >= 1e6.
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000;
    nanosleep(&ts, NULL);

#else

#error "Unsupported platform. msleep is not implemented for this platform."

#endif
}

// Atomic: flag words are shared across threads (a reactor thread and others
// both set/clear/read connection state words), and the plain
// read-modify-write here raced -- concurrent set/clear could lose an update.
// The intrinsics keep the declared uint64_t (no caller or layout change) and
// make each operation a single atomic RMW/load.
uint8_t vws_is_flag(const uint64_t* flags, uint64_t flag)
{
    return (__atomic_load_n(flags, __ATOMIC_SEQ_CST) & flag) == flag;
}

void vws_set_flag(uint64_t* flags, uint64_t flag)
{
    __atomic_fetch_or(flags, flag, __ATOMIC_SEQ_CST);
}

void vws_clear_flag(uint64_t* flags, uint64_t flag)
{
    __atomic_fetch_and(flags, ~flag, __ATOMIC_SEQ_CST);
}

char* vws_file_path(const char* root, const char* filename)
{
    // Initial guess for the required buffer size

    // +2 for slash and null terminator
    size_t size = strlen(root) + strlen(filename) + 2;
    char* path  = vws.malloc(size);

    if (path == NULL)
    {
        fprintf(stderr, "Memory allocation failed\n");
        return NULL;
    }

    // Attempt to write to the buffer. [vws V6] snprintf returns int, and a
    // NEGATIVE return (encoding error) stored into the old size_t `written`
    // became huge -- driving the resize below with written + 1 == 0 after
    // wrap-adjacent math and reallocating garbage. Keep it int and bail on
    // error before any size math.
    int written = snprintf(path, size, "%s/%s", root, filename);

    if (written < 0)
    {
        vws.free(path);
        return NULL;
    }

    // Check if the buffer was large enough
    if ((size_t)written >= size)
    {
        // Buffer was too small, allocate again with the correct size
        size = written + 1; // +1 for the null terminator
        char* temp = vws.realloc(path, size);

        if (temp == NULL)
        {
            fprintf(stderr, "Memory reallocation failed\n");
            free(path);
            return NULL;
        }

        path = temp;

        // Write again
        snprintf(path, size, "%s/%s", root, filename);
    }

    return path;
}

bool vws_cstr_to_long(cstr str, long* value)
{
    char* endptr;

    // To distinguish success/failure after call
    errno = 0;

    if (str == NULL || *str == '\0' || isspace(*str))
    {
        // String is empty or whitespace only
        return false;
    }

    *value = strtol(str, &endptr, 10);  // Base 10 conversion

    // Check for conversion errors or incomplete conversion
    if (errno == ERANGE)
    {
        // Value out of range for long
        return false;
    }
    if (*endptr != '\0' || endptr == str)
    {
        // Whole string wasn’t converted
        return false;
    }

    // Successful conversion
    return true;
}

//------------------------------------------------------------------------------
// Monotonic clock
//------------------------------------------------------------------------------

// Test-only override for vws_now_ms(); NULL in production (see vws.h).
uint64_t (*vws_now_ms_fn)(void) = NULL;

// Monotonic milliseconds for all liveness deadlines. The clock never moves
// backward and wall-clock/NTP steps do not change it, so a clock adjustment
// cannot trip a deadline or put one off.
uint64_t vws_now_ms(void)
{
    if (vws_now_ms_fn != NULL)
    {
        return vws_now_ms_fn();
    }

    #if defined(__windows__)

    return (uint64_t)GetTickCount64();

    #else

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;

    #endif
}
