/*
 * clipaudio.dll: native half of the clip-audio-fix Sunbird plugin.
 *
 * Discord Clips records a game's sound with WASAPI process loopback
 * (ActivateAudioInterfaceAsync on "VAD\Process_Loopback" with the game's PID).
 * This library hooks that path through Sunbird's own ShadowHook and:
 *
 *   1. Logs which process Discord asked to capture, so you can see whether it
 *      picked Roblox at all.
 *   2. Redirects a capture aimed at a Roblox launcher/bootstrapper (Bloxstrap,
 *      Fishstrap, RobloxPlayerLauncher, ...) to RobloxPlayerBeta.exe, the
 *      process that actually plays the game's sound.
 *   3. On the loopback IAudioClient it asks for the higher-quality resampler
 *      (SRC_DEFAULT_QUALITY) and a larger capture buffer, the two usual causes
 *      of crackle/pops when the game's output rate differs from the clip's.
 *   4. Counts "data discontinuity" and "silent" packets the capture reports,
 *      so the status button tells you whether audio was dropped or empty.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -shared -o clipaudio.dll clipaudio.c -lole32
 */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <tlhelp32.h>
#include <objbase.h>
#include <propidl.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <math.h>

#define EXPORT __declspec(dllexport)

/* ---- Sunbird native API (crates/runtime/src/native.rs, ABI version 1) ---- */
/* Only the leading fields are read; the struct is longer than this. */
typedef struct SunbirdApi {
   uint32_t  version;
   uintptr_t context;
   void (*log)(uintptr_t context, uint32_t level, const uint8_t *text, size_t len);
   int32_t (*hook)(uintptr_t context, void *target, void *detour, void **original);
   int32_t (*unhook)(uintptr_t context, void *target);
} SunbirdApi;

typedef void (*Reply)(void *slot, const uint8_t *bytes, size_t len);

enum { LOG_ERROR = 0, LOG_WARN = 1, LOG_INFO = 2, LOG_DEBUG = 3 };

static uintptr_t g_ctx;
static void (*g_log)(uintptr_t, uint32_t, const uint8_t *, size_t);
static int32_t (*g_hook)(uintptr_t, void *, void *, void **);
static volatile LONG g_active;

/* ---- Settings (pushed from JS through clip_config) ---- */
static volatile LONG g_redirect  = 1;
static volatile LONG g_hq        = 1;
static volatile LONG g_buffer_ms = 100;
static volatile LONG g_verbose   = 1;
#define MAX_LAUNCHERS 16
static WCHAR g_launchers[MAX_LAUNCHERS][64] = {
   L"Bloxstrap.exe", L"Fishstrap.exe", L"Voidstrap.exe", L"Froststrap.exe",
   L"Lunastrap.exe", L"RobloxPlayerLauncher.exe",
};
static int g_launcher_count = 6;
static SRWLOCK g_cfg_lock = SRWLOCK_INIT;

/* ---- Stats ---- */
static volatile LONG g_activations, g_redirected, g_inits, g_inits_changed, g_init_fallbacks;
static volatile LONG g_packets, g_discontinuities, g_silent;
static WCHAR g_last_target[128] = L"(none yet)";
static WCHAR g_last_format[128] = L"(none yet)";
static volatile LONG64 g_last_glitch_log;

/* ---- Level meter: is the captured audio actually non-zero? ---- */
static volatile LONG g_fmt_bits, g_fmt_float, g_fmt_channels; /* format of the latest loopback Initialize */
static volatile LONG g_metered, g_zero_packets, g_peak_all;    /* peak on a 0..32768 scale */
static volatile LONG g_win_metered, g_win_zero, g_win_peak;
static volatile LONG64 g_last_level_log;
static void logf_(uint32_t level, const char *fmt, ...);
static void to_utf8(const WCHAR *in, char *out, int cap);

static void atomic_max(volatile LONG *slot, LONG value) {
   LONG cur = *slot;
   while (value > cur) {
      LONG seen = InterlockedCompareExchange(slot, value, cur);
      if (seen == cur) break;
      cur = seen;
   }
}

static double dbfs(LONG peak) { return peak <= 0 ? -999.0 : 20.0 * log10((double)peak / 32768.0); }

/* Peak of one packet on a 0..32768 scale, or -1 when the format isn't metered. */
static LONG packet_peak(const BYTE *data, UINT32 frames) {
   LONG bits = g_fmt_bits, channels = g_fmt_channels;
   if (!data || !frames || channels <= 0 || channels > 16) return -1;
   UINT32 n = frames * (UINT32)channels;
   LONG peak = 0;
   if (bits == 16) {
      const int16_t *s = (const int16_t *)data;
      for (UINT32 i = 0; i < n; i++) {
         LONG v = s[i] < 0 ? -(LONG)s[i] : s[i];
         if (v > peak) peak = v;
      }
   } else if (bits == 32 && g_fmt_float) {
      const float *s = (const float *)data;
      float m = 0.0f;
      for (UINT32 i = 0; i < n; i++) {
         float v = s[i] < 0 ? -s[i] : s[i];
         if (v > m) m = v;
      }
      if (m > 1.0f) m = 1.0f;
      peak = (LONG)(m * 32768.0f);
   } else if (bits == 32) {
      const int32_t *s = (const int32_t *)data;
      for (UINT32 i = 0; i < n; i++) {
         int64_t v = s[i] < 0 ? -(int64_t)s[i] : s[i];
         LONG v16 = (LONG)(v >> 16);
         if (v16 > peak) peak = v16;
      }
   } else {
      return -1;
   }
   return peak;
}

static void meter(const BYTE *data, UINT32 frames, DWORD flags) {
   LONG peak = (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? 0 : packet_peak(data, frames);
   if (peak < 0) return;
   InterlockedIncrement(&g_metered);
   InterlockedIncrement(&g_win_metered);
   if (peak == 0) {
      InterlockedIncrement(&g_zero_packets);
      InterlockedIncrement(&g_win_zero);
   }
   atomic_max(&g_peak_all, peak);
   atomic_max(&g_win_peak, peak);

   LONG64 now = (LONG64)GetTickCount64();
   LONG64 last = g_last_level_log;
   if (now - last > 30000 && InterlockedCompareExchange64(&g_last_level_log, now, last) == last && last != 0) {
      LONG m = InterlockedExchange(&g_win_metered, 0);
      LONG z = InterlockedExchange(&g_win_zero, 0);
      LONG p = InterlockedExchange(&g_win_peak, 0);
      char t8[256];
      to_utf8(g_last_target, t8, sizeof t8);
      logf_(LOG_INFO, "last 30 s of %s: loudest %.1f dBFS, %ld%% of %ld packets all-zero", t8, dbfs(p),
            m ? (long)((LONGLONG)z * 100 / m) : 0L, (long)m);
   } else if (last == 0) {
      InterlockedCompareExchange64(&g_last_level_log, now, 0);
   }
}

/* ---- Tracked COM instances ---- */
#define MAX_TRACKED 32
static void *g_clients[MAX_TRACKED];
static void *g_captures[MAX_TRACKED];
static LONG g_client_next, g_capture_next;
static SRWLOCK g_set_lock = SRWLOCK_INIT;

static const GUID MY_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID MY_IID_IAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID MY_IID_Handler = {0x41d949ab, 0x9862, 0x444a, {0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb}};
static const GUID MY_IID_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID MY_IID_IAudioCaptureClient = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};

/* audioclientactivationparams.h, which MinGW doesn't ship. */
typedef struct ActivationParams {
   DWORD type; /* 1 = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK */
   DWORD pid;  /* AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS.TargetProcessId */
   DWORD mode; /* 0 = include target process tree, 1 = exclude */
} ActivationParams;

#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif

/* ---- Helpers ---- */

static void logf_(uint32_t level, const char *fmt, ...) {
   if (!g_log || !g_active) return;
   if (level >= LOG_DEBUG && !g_verbose) return;
   char buf[768];
   va_list ap;
   va_start(ap, fmt);
   int n = vsnprintf(buf, sizeof buf, fmt, ap);
   va_end(ap);
   if (n < 0) return;
   if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
   g_log(g_ctx, level, (const uint8_t *)buf, (size_t)n);
}

static void to_utf8(const WCHAR *in, char *out, int cap) {
   int n = WideCharToMultiByte(CP_UTF8, 0, in, -1, out, cap, NULL, NULL);
   if (n <= 0) out[0] = 0;
}

/* Name from a process snapshot, which works even for games whose anti-cheat
   refuses OpenProcess; FALSE only when the process is gone. */
static BOOL exe_name(DWORD pid, WCHAR *out, DWORD cap) {
   HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   if (snap != INVALID_HANDLE_VALUE) {
      PROCESSENTRY32W pe;
      pe.dwSize = sizeof pe;
      BOOL found = FALSE;
      if (Process32FirstW(snap, &pe)) {
         do {
            if (pe.th32ProcessID == pid) {
               lstrcpynW(out, pe.szExeFile, (int)cap);
               found = TRUE;
               break;
            }
         } while (Process32NextW(snap, &pe));
      }
      CloseHandle(snap);
      return found;
   }
   HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
   if (!h) return FALSE;
   WCHAR path[1024];
   DWORD n = ARRAYSIZE(path);
   BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
   CloseHandle(h);
   if (!ok) return FALSE;
   const WCHAR *base = wcsrchr(path, L'\\');
   base = base ? base + 1 : path;
   lstrcpynW(out, base, (int)cap);
   return TRUE;
}

static ULONGLONG creation_time(DWORD pid) {
   HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
   if (!h) return 0;
   FILETIME c, e, k, u;
   ULONGLONG t = 0;
   if (GetProcessTimes(h, &c, &e, &k, &u)) t = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
   CloseHandle(h);
   return t;
}

/* Newest running RobloxPlayerBeta.exe, or 0. */
static DWORD find_roblox_player(void) {
   HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   if (snap == INVALID_HANDLE_VALUE) return 0;
   PROCESSENTRY32W pe;
   pe.dwSize = sizeof pe;
   DWORD best = 0;
   ULONGLONG best_t = 0;
   if (Process32FirstW(snap, &pe)) {
      do {
         if (_wcsicmp(pe.szExeFile, L"RobloxPlayerBeta.exe") == 0) {
            ULONGLONG t = creation_time(pe.th32ProcessID);
            if (!best || t > best_t) {
               best = pe.th32ProcessID;
               best_t = t;
            }
         }
      } while (Process32NextW(snap, &pe));
   }
   CloseHandle(snap);
   return best;
}

static BOOL is_launcher(const WCHAR *name) {
   BOOL hit = FALSE;
   AcquireSRWLockShared(&g_cfg_lock);
   for (int i = 0; i < g_launcher_count; i++) {
      if (_wcsicmp(name, g_launchers[i]) == 0) {
         hit = TRUE;
         break;
      }
   }
   ReleaseSRWLockShared(&g_cfg_lock);
   return hit;
}

static void track(void **set, LONG *next, void *ptr) {
   AcquireSRWLockExclusive(&g_set_lock);
   for (int i = 0; i < MAX_TRACKED; i++) {
      if (set[i] == ptr) {
         ReleaseSRWLockExclusive(&g_set_lock);
         return;
      }
   }
   set[*next % MAX_TRACKED] = ptr;
   (*next)++;
   ReleaseSRWLockExclusive(&g_set_lock);
}

static BOOL tracked(void **set, void *ptr) {
   BOOL hit = FALSE;
   AcquireSRWLockShared(&g_set_lock);
   for (int i = 0; i < MAX_TRACKED; i++) {
      if (set[i] == ptr) {
         hit = TRUE;
         break;
      }
   }
   ReleaseSRWLockShared(&g_set_lock);
   return hit;
}

/* ---- IAudioCaptureClient::GetBuffer ---- */

typedef HRESULT(STDMETHODCALLTYPE *GetBufferFn)(IAudioCaptureClient *, BYTE **, UINT32 *, DWORD *, UINT64 *, UINT64 *);
static GetBufferFn g_orig_getbuffer;
static void *g_getbuffer_target;

static HRESULT STDMETHODCALLTYPE getbuffer_detour(IAudioCaptureClient *self, BYTE **data, UINT32 *frames, DWORD *flags,
                                                  UINT64 *devpos, UINT64 *qpcpos) {
   HRESULT hr = g_orig_getbuffer(self, data, frames, flags, devpos, qpcpos);
   if (hr == S_OK && g_active && flags && tracked(g_captures, self)) {
      InterlockedIncrement(&g_packets);
      if (*flags & AUDCLNT_BUFFERFLAGS_SILENT) InterlockedIncrement(&g_silent);
      if (data && frames) meter(*data, *frames, *flags);
      if (*flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
         LONG total = InterlockedIncrement(&g_discontinuities);
         LONG64 now = (LONG64)GetTickCount64();
         LONG64 last = g_last_glitch_log;
         if (now - last > 10000 && InterlockedCompareExchange64(&g_last_glitch_log, now, last) == last)
            logf_(LOG_WARN, "clip audio dropped samples (discontinuity #%ld): Discord read the capture too late", total);
      }
   }
   return hr;
}

/* ---- IAudioClient::GetService ---- */

typedef HRESULT(STDMETHODCALLTYPE *GetServiceFn)(IAudioClient *, REFIID, void **);
static GetServiceFn g_orig_getservice;
static void *g_getservice_target;

static void hook_once(void **target_slot, void *target, void *detour, void **original, const char *what) {
   if (*target_slot == target) return;
   if (*target_slot) {
      logf_(LOG_WARN, "%s: a second implementation showed up, leaving it unhooked", what);
      return;
   }
   int32_t rc = g_hook(g_ctx, target, detour, original);
   if (rc == 0) {
      *target_slot = target;
      logf_(LOG_DEBUG, "hooked %s at %p", what, target);
   } else {
      logf_(LOG_WARN, "could not hook %s (%d)", what, rc);
   }
}

static HRESULT STDMETHODCALLTYPE getservice_detour(IAudioClient *self, REFIID riid, void **out) {
   HRESULT hr = g_orig_getservice(self, riid, out);
   if (SUCCEEDED(hr) && g_active && out && *out && IsEqualGUID(riid, &MY_IID_IAudioCaptureClient) &&
       tracked(g_clients, self)) {
      void *capture = *out;
      track(g_captures, &g_capture_next, capture);
      void **vtbl = *(void ***)capture;
      hook_once(&g_getbuffer_target, vtbl[3], (void *)getbuffer_detour, (void **)&g_orig_getbuffer,
                "IAudioCaptureClient::GetBuffer");
   }
   return hr;
}

/* ---- IAudioClient::Initialize ---- */

typedef HRESULT(STDMETHODCALLTYPE *InitFn)(IAudioClient *, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME,
                                           const WAVEFORMATEX *, LPCGUID);
static InitFn g_orig_init;
static void *g_init_target;

static HRESULT STDMETHODCALLTYPE init_detour(IAudioClient *self, AUDCLNT_SHAREMODE mode, DWORD flags,
                                             REFERENCE_TIME buffer, REFERENCE_TIME period, const WAVEFORMATEX *fmt,
                                             LPCGUID session) {
   if (!g_active || !tracked(g_clients, self)) return g_orig_init(self, mode, flags, buffer, period, fmt, session);

   InterlockedIncrement(&g_inits);
   DWORD nflags = flags;
   REFERENCE_TIME nbuffer = buffer;
   if (g_hq && (flags & AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM)) nflags |= AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
   REFERENCE_TIME want = (REFERENCE_TIME)g_buffer_ms * 10000; /* 100 ns units */
   if (want > 0 && mode == AUDCLNT_SHAREMODE_SHARED && buffer < want) nbuffer = want;

   if (fmt) {
      swprintf(g_last_format, ARRAYSIZE(g_last_format), L"%lu Hz, %u ch, %u-bit, tag 0x%x", (unsigned long)fmt->nSamplesPerSec,
               fmt->nChannels, fmt->wBitsPerSample, fmt->wFormatTag);
      BOOL is_float = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
      if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
         /* SubFormat GUID's first DWORD: 1 = PCM, 3 = IEEE float. */
         const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)fmt;
         is_float = ext->SubFormat.Data1 == 3;
      }
      InterlockedExchange(&g_fmt_channels, fmt->nChannels);
      InterlockedExchange(&g_fmt_float, is_float);
      InterlockedExchange(&g_fmt_bits, fmt->wBitsPerSample);
   }
   char f8[160];
   to_utf8(g_last_format, f8, sizeof f8);
   logf_(LOG_INFO, "loopback Initialize: %s, flags 0x%08lx -> 0x%08lx, buffer %lld ms -> %lld ms", f8,
         (unsigned long)flags, (unsigned long)nflags, (long long)(buffer / 10000), (long long)(nbuffer / 10000));

   HRESULT hr = g_orig_init(self, mode, nflags, nbuffer, period, fmt, session);
   if (FAILED(hr) && (nflags != flags || nbuffer != buffer)) {
      InterlockedIncrement(&g_init_fallbacks);
      logf_(LOG_WARN, "Windows refused the tuned settings (0x%08lx), using Discord's own", (unsigned long)hr);
      hr = g_orig_init(self, mode, flags, buffer, period, fmt, session);
   } else if (SUCCEEDED(hr) && (nflags != flags || nbuffer != buffer)) {
      InterlockedIncrement(&g_inits_changed);
   }
   if (FAILED(hr)) logf_(LOG_WARN, "loopback Initialize failed: 0x%08lx", (unsigned long)hr);
   return hr;
}

static void note_loopback_client(IAudioClient *client) {
   track(g_clients, &g_client_next, client);
   void **vtbl = *(void ***)client;
   hook_once(&g_init_target, vtbl[3], (void *)init_detour, (void **)&g_orig_init, "IAudioClient::Initialize");
   hook_once(&g_getservice_target, vtbl[14], (void *)getservice_detour, (void **)&g_orig_getservice,
             "IAudioClient::GetService");
}

/* ---- Completion handler wrapper ---- */

typedef struct Wrapper {
   IActivateAudioInterfaceCompletionHandler iface;
   volatile LONG refs;
   IActivateAudioInterfaceCompletionHandler *inner;
} Wrapper;

static HRESULT STDMETHODCALLTYPE w_qi(IActivateAudioInterfaceCompletionHandler *This, REFIID riid, void **out) {
   if (!out) return E_POINTER;
   if (IsEqualGUID(riid, &MY_IID_IUnknown) || IsEqualGUID(riid, &MY_IID_Handler) || IsEqualGUID(riid, &MY_IID_IAgileObject)) {
      *out = This;
      InterlockedIncrement(&((Wrapper *)This)->refs);
      return S_OK;
   }
   *out = NULL;
   return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE w_addref(IActivateAudioInterfaceCompletionHandler *This) {
   return (ULONG)InterlockedIncrement(&((Wrapper *)This)->refs);
}

static ULONG STDMETHODCALLTYPE w_release(IActivateAudioInterfaceCompletionHandler *This) {
   Wrapper *w = (Wrapper *)This;
   LONG left = InterlockedDecrement(&w->refs);
   if (left == 0) {
      IActivateAudioInterfaceCompletionHandler_Release(w->inner);
      CoTaskMemFree(w);
   }
   return (ULONG)left;
}

static HRESULT STDMETHODCALLTYPE w_completed(IActivateAudioInterfaceCompletionHandler *This,
                                             IActivateAudioInterfaceAsyncOperation *op) {
   Wrapper *w = (Wrapper *)This;
   if (g_active && op) {
      HRESULT ahr = E_FAIL;
      IUnknown *unk = NULL;
      if (SUCCEEDED(IActivateAudioInterfaceAsyncOperation_GetActivateResult(op, &ahr, &unk)) && SUCCEEDED(ahr) && unk) {
         IAudioClient *client = NULL;
         if (SUCCEEDED(IUnknown_QueryInterface(unk, &MY_IID_IAudioClient, (void **)&client)) && client) {
            note_loopback_client(client);
            IAudioClient_Release(client);
         }
         IUnknown_Release(unk);
      } else {
         logf_(LOG_WARN, "process loopback activation failed: 0x%08lx", (unsigned long)ahr);
      }
   }
   return IActivateAudioInterfaceCompletionHandler_ActivateCompleted(w->inner, op);
}

static IActivateAudioInterfaceCompletionHandlerVtbl g_wrapper_vtbl = {w_qi, w_addref, w_release, w_completed};

static IActivateAudioInterfaceCompletionHandler *wrap(IActivateAudioInterfaceCompletionHandler *inner) {
   Wrapper *w = (Wrapper *)CoTaskMemAlloc(sizeof *w);
   if (!w) return NULL;
   w->iface.lpVtbl = &g_wrapper_vtbl;
   w->refs = 1;
   w->inner = inner;
   IActivateAudioInterfaceCompletionHandler_AddRef(inner);
   return &w->iface;
}

/* ---- ActivateAudioInterfaceAsync ---- */

typedef HRESULT(WINAPI *ActivateFn)(LPCWSTR, REFIID, PROPVARIANT *, IActivateAudioInterfaceCompletionHandler *,
                                    IActivateAudioInterfaceAsyncOperation **);
static ActivateFn g_orig_activate;
static void *g_activate_target;

static HRESULT WINAPI activate_detour(LPCWSTR path, REFIID riid, PROPVARIANT *params,
                                      IActivateAudioInterfaceCompletionHandler *handler,
                                      IActivateAudioInterfaceAsyncOperation **op) {
   if (!g_active || !path || _wcsicmp(path, L"VAD\\Process_Loopback") != 0 || !params || params->vt != VT_BLOB ||
       params->blob.cbSize < sizeof(ActivationParams) || !params->blob.pBlobData)
      return g_orig_activate(path, riid, params, handler, op);

   ActivationParams *in = (ActivationParams *)params->blob.pBlobData;
   if (in->type != 1) return g_orig_activate(path, riid, params, handler, op);

   InterlockedIncrement(&g_activations);
   WCHAR name[128] = L"";
   BOOL alive = exe_name(in->pid, name, ARRAYSIZE(name));
   if (!alive) lstrcpyW(name, L"(process has exited)");

   char n8[256];
   to_utf8(name, n8, sizeof n8);
   logf_(LOG_INFO, "Discord is capturing game audio from PID %lu %s (%s process tree)", (unsigned long)in->pid, n8,
         in->mode == 0 ? "including its" : "excluding its");

   PROPVARIANT *use = params;
   DWORD target = in->pid;
   if (g_redirect && _wcsicmp(name, L"RobloxPlayerBeta.exe") != 0 && (!alive || is_launcher(name))) {
      DWORD player = find_roblox_player();
      if (player && player != in->pid) {
         /* Deliberately leaked (12 + 24 bytes per clip session): the activation
            is asynchronous and may read the parameters after we return. */
         ActivationParams *copy = (ActivationParams *)CoTaskMemAlloc(sizeof *copy);
         PROPVARIANT *pv = (PROPVARIANT *)CoTaskMemAlloc(sizeof *pv);
         if (copy && pv) {
            *copy = *in;
            copy->pid = player;
            copy->mode = 0; /* include RobloxPlayerBeta's own tree */
            memset(pv, 0, sizeof *pv);
            pv->vt = VT_BLOB;
            pv->blob.cbSize = sizeof *copy;
            pv->blob.pBlobData = (BYTE *)copy;
            use = pv;
            target = player;
            InterlockedIncrement(&g_redirected);
            logf_(LOG_INFO, "redirected the capture from %s to RobloxPlayerBeta.exe (PID %lu)", n8, (unsigned long)player);
         } else {
            if (copy) CoTaskMemFree(copy);
            if (pv) CoTaskMemFree(pv);
         }
      }
   }

   WCHAR final_name[128];
   if (target != in->pid) lstrcpyW(final_name, L"RobloxPlayerBeta.exe");
   else lstrcpynW(final_name, name, ARRAYSIZE(final_name));
   swprintf(g_last_target, ARRAYSIZE(g_last_target), L"%ls (PID %lu)%ls", final_name, (unsigned long)target,
            target != in->pid ? L" [redirected]" : L"");

   IActivateAudioInterfaceCompletionHandler *h = handler;
   IActivateAudioInterfaceCompletionHandler *wrapped = handler ? wrap(handler) : NULL;
   if (wrapped) h = wrapped;
   HRESULT hr = g_orig_activate(path, riid, use, h, op);
   if (wrapped) IActivateAudioInterfaceCompletionHandler_Release(wrapped);
   if (FAILED(hr)) logf_(LOG_WARN, "ActivateAudioInterfaceAsync failed: 0x%08lx", (unsigned long)hr);
   return hr;
}

/* ---- Exports ---- */

EXPORT int32_t sunbird_native_init(const SunbirdApi *api) {
   if (!api || api->version < 1) return 1;
   g_ctx = api->context;
   g_log = api->log;
   g_hook = api->hook;
   /* A reload runs init again on the same image, with every hook already removed. */
   g_activate_target = g_init_target = g_getservice_target = g_getbuffer_target = NULL;
   InterlockedExchange(&g_active, 1);

   HMODULE mm = LoadLibraryW(L"mmdevapi.dll");
   void *fn = mm ? (void *)GetProcAddress(mm, "ActivateAudioInterfaceAsync") : NULL;
   if (!fn) {
      logf_(LOG_ERROR, "mmdevapi.dll has no ActivateAudioInterfaceAsync");
      InterlockedExchange(&g_active, 0);
      return 2;
   }
   int32_t rc = g_hook(g_ctx, fn, (void *)activate_detour, (void **)&g_orig_activate);
   if (rc != 0) {
      logf_(LOG_ERROR, "could not hook ActivateAudioInterfaceAsync (%d)", rc);
      InterlockedExchange(&g_active, 0);
      return 3;
   }
   g_activate_target = fn;
   logf_(LOG_INFO, "watching game-audio captures; start (or restart) a game to record a clip");
   return 0;
}

EXPORT void sunbird_native_unload(void) { InterlockedExchange(&g_active, 0); }

/* "key=value;key=value". Keys: redirect, hq, buffer_ms, verbose, launchers (comma list). */
EXPORT void clip_config(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   char buf[2048];
   if (len >= sizeof buf) len = sizeof buf - 1;
   memcpy(buf, arg, len);
   buf[len] = 0;
   char *save = NULL;
   for (char *kv = strtok_r(buf, ";", &save); kv; kv = strtok_r(NULL, ";", &save)) {
      char *eq = strchr(kv, '=');
      if (!eq) continue;
      *eq = 0;
      const char *k = kv, *v = eq + 1;
      if (!strcmp(k, "redirect")) InterlockedExchange(&g_redirect, atoi(v) != 0);
      else if (!strcmp(k, "hq")) InterlockedExchange(&g_hq, atoi(v) != 0);
      else if (!strcmp(k, "verbose")) InterlockedExchange(&g_verbose, atoi(v) != 0);
      else if (!strcmp(k, "buffer_ms")) {
         int ms = atoi(v);
         if (ms < 0) ms = 0;
         if (ms > 500) ms = 500;
         InterlockedExchange(&g_buffer_ms, ms);
      } else if (!strcmp(k, "launchers")) {
         AcquireSRWLockExclusive(&g_cfg_lock);
         g_launcher_count = 0;
         char *save2 = NULL;
         char list[1024];
         lstrcpynA(list, v, sizeof list);
         for (char *item = strtok_r(list, ",", &save2); item && g_launcher_count < MAX_LAUNCHERS;
              item = strtok_r(NULL, ",", &save2)) {
            while (*item == ' ') item++;
            char *end = item + strlen(item);
            while (end > item && end[-1] == ' ') *--end = 0;
            if (!*item) continue;
            MultiByteToWideChar(CP_UTF8, 0, item, -1, g_launchers[g_launcher_count], 64);
            g_launchers[g_launcher_count][63] = 0;
            g_launcher_count++;
         }
         ReleaseSRWLockExclusive(&g_cfg_lock);
      }
   }
   if (reply) reply(slot, (const uint8_t *)"ok", 2);
}

EXPORT void clip_status(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   (void)arg;
   (void)len;
   char target[256], format[256], out[1024];
   to_utf8(g_last_target, target, sizeof target);
   to_utf8(g_last_format, format, sizeof format);
   LONG packets = g_packets, silent = g_silent;
   int n = snprintf(out, sizeof out,
                    "Captures: %ld (redirected %ld). Last target: %s. Format: %s. "
                    "Tuned inits: %ld/%ld (fell back %ld). Packets: %ld, dropped: %ld. "
                    "Level: %ld%% of packets all-zero, loudest %.1f dBFS since load.",
                    g_activations, g_redirected, target, format, g_inits_changed, g_inits, g_init_fallbacks, packets,
                    g_discontinuities, g_metered ? (long)((LONGLONG)g_zero_packets * 100 / g_metered) : 0L,
                    dbfs(g_peak_all));
   (void)silent;
   if (n < 0) n = 0;
   if ((size_t)n >= sizeof out) n = (int)sizeof out - 1;
   if (reply) reply(slot, (const uint8_t *)out, (size_t)n);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
   (void)inst;
   (void)reserved;
   if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(inst);
   return TRUE;
}
