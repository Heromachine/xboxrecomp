/*
 * kernel_rtl.c - Xbox Runtime Library Functions
 *
 * Implements Rtl* functions: critical sections, string init/conversion,
 * NTSTATUS→Win32 error mapping, time conversion, sprintf variants.
 *
 * Most of these map 1:1 to Win32 CRT functions.
 */

#include "kernel.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>

/* ============================================================================
 * String Initialization
 * ============================================================================ */

VOID __stdcall xbox_RtlInitAnsiString(PXBOX_ANSI_STRING DestinationString, const char* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)strlen(SourceString);
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + 1;
        DestinationString->Buffer = (PCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

VOID __stdcall xbox_RtlInitUnicodeString(PXBOX_UNICODE_STRING DestinationString, const WCHAR* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)(wcslen(SourceString) * sizeof(WCHAR));
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + sizeof(WCHAR);
        DestinationString->Buffer = (PWCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

/* ============================================================================
 * String Conversion (ANSI ↔ Unicode)
 * ============================================================================ */

NTSTATUS __stdcall xbox_RtlAnsiStringToUnicodeString(
    PXBOX_UNICODE_STRING DestinationString,
    PXBOX_ANSI_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG unicode_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    unicode_len = (SourceString->Length + 1) * sizeof(WCHAR);

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PWCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, unicode_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)unicode_len;
    } else if (DestinationString->MaximumLength < unicode_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = MultiByteToWideChar(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length,
        DestinationString->Buffer, DestinationString->MaximumLength / sizeof(WCHAR));

    if (result > 0) {
        DestinationString->Length = (USHORT)(result * sizeof(WCHAR));
        DestinationString->Buffer[result] = L'\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_RtlUnicodeStringToAnsiString(
    PXBOX_ANSI_STRING DestinationString,
    PXBOX_UNICODE_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG ansi_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    ansi_len = SourceString->Length / sizeof(WCHAR) + 1;

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ansi_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)ansi_len;
    } else if (DestinationString->MaximumLength < ansi_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = WideCharToMultiByte(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length / sizeof(WCHAR),
        DestinationString->Buffer, DestinationString->MaximumLength,
        NULL, NULL);

    if (result >= 0) {
        DestinationString->Length = (USHORT)result;
        if ((USHORT)result < DestinationString->MaximumLength)
            DestinationString->Buffer[result] = '\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

/* ============================================================================
 * String Comparison
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlEqualString(
    PXBOX_ANSI_STRING String1,
    PXBOX_ANSI_STRING String2,
    BOOLEAN CaseInSensitive)
{
    if (String1->Length != String2->Length)
        return FALSE;

    if (CaseInSensitive)
        return _strnicmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
    else
        return strncmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
}

/*
 * RtlCompareMemoryUlong - Scans memory for a ULONG pattern.
 * Returns the number of bytes that matched.
 */
ULONG __stdcall xbox_RtlCompareMemoryUlong(PVOID Source, ULONG Length, ULONG Pattern)
{
    PULONG src = (PULONG)Source;
    ULONG count = Length / sizeof(ULONG);

    for (ULONG i = 0; i < count; i++) {
        if (src[i] != Pattern)
            return i * sizeof(ULONG);
    }
    return count * sizeof(ULONG);
}

/* ============================================================================
 * Critical Sections
 * ============================================================================ */

/*
 * Guest threads run as parallel host threads (bridge_thread_main), so a guest
 * critical section has to exclude for real. These used to be no-ops, on the
 * belief that the game ran single-threaded. On 2026-12-02 a Breakdown session
 * froze with four threads spinning in an XDK list at 0x004442E8 that its
 * critical section, 0x00444354, should have guarded: two inserts of the same
 * node had left that node pointing to itself.
 *
 * The Xbox RTL_CRITICAL_SECTION (28 bytes, 32-bit pointers) cannot hold a
 * Windows one, so each guest section gets a native shadow, looked up by its
 * address and made on first use (a zeroed static section can be entered
 * without RtlInitializeCriticalSection ever being called). The guest structure
 * is not touched. Native sections are recursive, as the Xbox ones are.
 *
 * XBOXRECOMP_GUEST_CS=0 brings back the no-ops. A [GUESTCS] line every 5 s
 * reports use and contention, and a wait over 2 s names the section and its
 * owner, since that is most likely a deadlock.
 */

#define GUEST_CS_SLOTS 4096             /* power of two; filled to 3/4 at most */

typedef struct {
    void *key;                          /* native address of the guest section */
    CRITICAL_SECTION cs;
} guest_cs_shadow;

extern ptrdiff_t g_xbox_mem_offset;
static guest_cs_shadow g_guest_cs[GUEST_CS_SLOTS];
static SRWLOCK g_guest_cs_table = SRWLOCK_INIT;
static CRITICAL_SECTION g_guest_cs_overflow;   /* shared once the table is full */
static LONG g_guest_cs_count;
static INIT_ONCE g_guest_cs_once = INIT_ONCE_STATIC_INIT;
static int g_guest_cs_on;
static volatile LONG g_guest_cs_enters, g_guest_cs_contended, g_guest_cs_bad_leaves;
static volatile LONG g_guest_cs_bad_total;
static volatile LONG64 g_guest_cs_wait_ticks, g_guest_cs_max_wait;
static LARGE_INTEGER g_guest_cs_freq;

static uint32_t guest_cs_va(const void *p)
{
    return (uint32_t)((uintptr_t)p - (uintptr_t)g_xbox_mem_offset);
}

static DWORD WINAPI guest_cs_report_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        Sleep(5000);
        LONG enters = InterlockedExchange(&g_guest_cs_enters, 0);
        LONG contended = InterlockedExchange(&g_guest_cs_contended, 0);
        LONG bad = InterlockedExchange(&g_guest_cs_bad_leaves, 0);
        LONG64 wait = InterlockedExchange64(&g_guest_cs_wait_ticks, 0);
        LONG64 mx = InterlockedExchange64(&g_guest_cs_max_wait, 0);
        fprintf(stderr, "[GUESTCS] %ld enters, %ld contended, waited %.1f ms "
                "(longest %.2f ms), %ld sections, %ld unowned leaves over ~5 s\n",
                enters, contended,
                (double)wait * 1000.0 / (double)g_guest_cs_freq.QuadPart,
                (double)mx * 1000.0 / (double)g_guest_cs_freq.QuadPart,
                g_guest_cs_count, bad);
        fflush(stderr);
    }
    return 0;
}

static BOOL CALLBACK guest_cs_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    const char *e = getenv("XBOXRECOMP_GUEST_CS");
    (void)once; (void)param; (void)ctx;
    g_guest_cs_on = !(e && e[0] == '0');
    InitializeCriticalSectionAndSpinCount(&g_guest_cs_overflow, 4000);
    QueryPerformanceFrequency(&g_guest_cs_freq);
    fprintf(stderr, "[GUESTCS] guest critical sections %s\n",
            g_guest_cs_on ? "ON" : "OFF, no-ops (XBOXRECOMP_GUEST_CS=0)");
    fflush(stderr);
    if (g_guest_cs_on)
        CloseHandle(CreateThread(NULL, 0, guest_cs_report_thread, NULL, 0, NULL));
    return TRUE;
}

/* The native shadow of a guest section, made on first use; NULL when off. */
static CRITICAL_SECTION *guest_cs_shadow_of(void *key)
{
    CRITICAL_SECTION *found = NULL;
    uint32_t h, i;

    InitOnceExecuteOnce(&g_guest_cs_once, guest_cs_init, NULL, NULL);
    if (!g_guest_cs_on || !key)
        return NULL;
    h = (uint32_t)(((uintptr_t)key >> 2) * 2654435761u) & (GUEST_CS_SLOTS - 1);

    AcquireSRWLockShared(&g_guest_cs_table);
    for (i = 0; i < GUEST_CS_SLOTS; i++) {
        guest_cs_shadow *s = &g_guest_cs[(h + i) & (GUEST_CS_SLOTS - 1)];
        if (s->key == key) { found = &s->cs; break; }
        if (!s->key) break;
    }
    ReleaseSRWLockShared(&g_guest_cs_table);
    if (found)
        return found;

    /* Not there: look again under the exclusive lock (another thread may
     * have just added it), then add it. */
    AcquireSRWLockExclusive(&g_guest_cs_table);
    for (i = 0; i < GUEST_CS_SLOTS; i++) {
        guest_cs_shadow *s = &g_guest_cs[(h + i) & (GUEST_CS_SLOTS - 1)];
        if (s->key == key) { found = &s->cs; break; }
        if (!s->key) {
            if (g_guest_cs_count >= GUEST_CS_SLOTS / 4 * 3)
                break;
            InitializeCriticalSectionAndSpinCount(&s->cs, 4000);
            s->key = key;
            g_guest_cs_count++;
            found = &s->cs;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_guest_cs_table);
    if (!found) {
        static volatile LONG warned;
        if (!InterlockedExchange(&warned, 1)) {
            fprintf(stderr, "[GUESTCS] WARNING: shadow table full (%ld sections); "
                    "0x%08X and any later section share one lock\n",
                    g_guest_cs_count, guest_cs_va(key));
            fflush(stderr);
        }
        found = &g_guest_cs_overflow;
    }
    return found;
}

VOID __stdcall xbox_RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    CRITICAL_SECTION *cs = guest_cs_shadow_of(CriticalSection);
    LARGE_INTEGER t0, t1;
    LONG64 d, cur;
    int warned = 0;

    if (!cs)
        return;
    InterlockedIncrement(&g_guest_cs_enters);
    if (TryEnterCriticalSection(cs))
        return;
    QueryPerformanceCounter(&t0);
    /* Polled rather than EnterCriticalSection so a probable deadlock names
     * itself after 2 s. Short waits yield; longer ones sleep 1 ms (the
     * timer resolution is 1 ms, see kernel_thunks.c). */
    for (;;) {
        if (TryEnterCriticalSection(cs))
            break;
        QueryPerformanceCounter(&t1);
        d = t1.QuadPart - t0.QuadPart;
        if (!warned && d > 2 * g_guest_cs_freq.QuadPart) {
            warned = 1;
            fprintf(stderr, "[GUESTCS] WARNING: thread %lu waiting > 2 s for guest "
                    "section 0x%08X, held by thread %lu (recursion %ld)\n",
                    GetCurrentThreadId(), guest_cs_va(CriticalSection),
                    (unsigned long)(uintptr_t)cs->OwningThread, cs->RecursionCount);
            fflush(stderr);
        }
        if (d < g_guest_cs_freq.QuadPart / 500)
            SwitchToThread();
        else
            Sleep(1);
    }
    QueryPerformanceCounter(&t1);
    d = t1.QuadPart - t0.QuadPart;
    InterlockedIncrement(&g_guest_cs_contended);
    InterlockedAdd64(&g_guest_cs_wait_ticks, d);
    while (d > (cur = g_guest_cs_max_wait) &&
           InterlockedCompareExchange64(&g_guest_cs_max_wait, d, cur) != cur)
        ;
}

VOID __stdcall xbox_RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    CRITICAL_SECTION *cs = guest_cs_shadow_of(CriticalSection);

    if (!cs)
        return;
    /* Leaving a native section this thread does not hold would break it for
     * every thread, so a guest leave without a matching enter is counted
     * and skipped. */
    if ((DWORD)(uintptr_t)cs->OwningThread != GetCurrentThreadId()) {
        InterlockedIncrement(&g_guest_cs_bad_leaves);
        if (InterlockedIncrement(&g_guest_cs_bad_total) <= 5) {
            fprintf(stderr, "[GUESTCS] thread %lu left guest section 0x%08X "
                    "without holding it (held by thread %lu); skipped\n",
                    GetCurrentThreadId(), guest_cs_va(CriticalSection),
                    (unsigned long)(uintptr_t)cs->OwningThread);
            fflush(stderr);
        }
        return;
    }
    LeaveCriticalSection(cs);
}

VOID __stdcall xbox_RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    /* Makes the shadow now; one already there (the same address initialised
     * again) is kept as it is. */
    (void)guest_cs_shadow_of(CriticalSection);
}

/* ============================================================================
 * NTSTATUS → Win32 Error Code Mapping
 * ============================================================================ */

ULONG __stdcall xbox_RtlNtStatusToDosError(NTSTATUS Status)
{
    switch (Status) {
        case STATUS_SUCCESS:                    return ERROR_SUCCESS;
        case STATUS_INVALID_PARAMETER:          return ERROR_INVALID_PARAMETER;
        case STATUS_NO_MEMORY:                  return ERROR_NOT_ENOUGH_MEMORY;
        case STATUS_INSUFFICIENT_RESOURCES:     return ERROR_NO_SYSTEM_RESOURCES;
        case STATUS_ACCESS_DENIED:              return ERROR_ACCESS_DENIED;
        case STATUS_OBJECT_NAME_NOT_FOUND:      return ERROR_FILE_NOT_FOUND;
        case STATUS_OBJECT_PATH_NOT_FOUND:      return ERROR_PATH_NOT_FOUND;
        case STATUS_OBJECT_NAME_COLLISION:      return ERROR_ALREADY_EXISTS;
        case STATUS_NO_SUCH_FILE:               return ERROR_FILE_NOT_FOUND;
        case STATUS_END_OF_FILE:                return ERROR_HANDLE_EOF;
        case STATUS_INVALID_HANDLE:             return ERROR_INVALID_HANDLE;
        case STATUS_NOT_IMPLEMENTED:            return ERROR_CALL_NOT_IMPLEMENTED;
        case STATUS_UNSUCCESSFUL:               return ERROR_GEN_FAILURE;
        case STATUS_PENDING:                    return ERROR_IO_PENDING;
        case STATUS_BUFFER_OVERFLOW:            return ERROR_MORE_DATA;
        case STATUS_NO_MORE_FILES:              return ERROR_NO_MORE_FILES;
        case STATUS_NOT_SUPPORTED:              return ERROR_NOT_SUPPORTED;
        case STATUS_CANCELLED:                  return ERROR_CANCELLED;
        case STATUS_ALREADY_COMMITTED:          return ERROR_COMMITMENT_LIMIT;
        default:
            /* Fall back to RtlNtStatusToDosError from ntdll if available */
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_RTL,
                "RtlNtStatusToDosError: unmapped status 0x%08X", Status);
            return ERROR_MR_MID_NOT_FOUND;
    }
}

/* ============================================================================
 * Time Conversion
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlTimeFieldsToTime(PXBOX_TIME_FIELDS TimeFields, PLARGE_INTEGER Time)
{
    SYSTEMTIME st;
    FILETIME ft;

    st.wYear         = (WORD)TimeFields->Year;
    st.wMonth        = (WORD)TimeFields->Month;
    st.wDayOfWeek    = (WORD)TimeFields->Weekday;
    st.wDay          = (WORD)TimeFields->Day;
    st.wHour         = (WORD)TimeFields->Hour;
    st.wMinute       = (WORD)TimeFields->Minute;
    st.wSecond       = (WORD)TimeFields->Second;
    st.wMilliseconds = (WORD)TimeFields->Milliseconds;

    if (!SystemTimeToFileTime(&st, &ft))
        return FALSE;

    Time->LowPart  = ft.dwLowDateTime;
    Time->HighPart = ft.dwHighDateTime;
    return TRUE;
}

VOID __stdcall xbox_RtlTimeToTimeFields(PLARGE_INTEGER Time, PXBOX_TIME_FIELDS TimeFields)
{
    FILETIME ft;
    SYSTEMTIME st;

    ft.dwLowDateTime  = Time->LowPart;
    ft.dwHighDateTime = Time->HighPart;

    if (FileTimeToSystemTime(&ft, &st)) {
        TimeFields->Year         = (SHORT)st.wYear;
        TimeFields->Month        = (SHORT)st.wMonth;
        TimeFields->Day          = (SHORT)st.wDay;
        TimeFields->Hour         = (SHORT)st.wHour;
        TimeFields->Minute       = (SHORT)st.wMinute;
        TimeFields->Second       = (SHORT)st.wSecond;
        TimeFields->Milliseconds = (SHORT)st.wMilliseconds;
        TimeFields->Weekday      = (SHORT)st.wDayOfWeek;
    } else {
        memset(TimeFields, 0, sizeof(XBOX_TIME_FIELDS));
    }
}

/* ============================================================================
 * Exception Handling
 * ============================================================================ */

VOID __stdcall xbox_RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PVOID ExceptionRecord, PVOID ReturnValue)
{
    /* Delegate to Win32 RtlUnwind */
    RtlUnwind(TargetFrame, TargetIp, (PEXCEPTION_RECORD)ExceptionRecord, ReturnValue);
}

VOID __stdcall xbox_RtlRaiseException(PVOID ExceptionRecord)
{
    RaiseException(
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionCode,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionFlags,
        ((PEXCEPTION_RECORD)ExceptionRecord)->NumberParameters,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionInformation);
}

VOID __stdcall xbox_RtlRip(PCHAR ApiName, PCHAR Expression, PCHAR Message)
{
    xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL, "RtlRip: %s - %s: %s",
        ApiName ? ApiName : "?",
        Expression ? Expression : "?",
        Message ? Message : "?");

#ifdef _DEBUG
    DebugBreak();
#endif
}

/* ============================================================================
 * String Formatting (Rtl sprintf variants → CRT)
 * ============================================================================ */

int __cdecl xbox_RtlSnprintf(char* buffer, size_t count, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsnprintf(buffer, count, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlSprintf(char* buffer, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsprintf(buffer, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlVsnprintf(char* buffer, size_t count, const char* format, va_list argptr)
{
    return vsnprintf(buffer, count, format, argptr);
}

int __cdecl xbox_RtlVsprintf(char* buffer, const char* format, va_list argptr)
{
    return vsprintf(buffer, format, argptr);
}
