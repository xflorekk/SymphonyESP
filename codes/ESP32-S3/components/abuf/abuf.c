/**
 * @file abuf.c
 * @brief Implementacja bufora cyklicznego SPSC.
 *
 * Kluczowe decyzje implementacyjne (patrz abuf.h i komentarze poniżej):
 *  - Struktura kontrolna ZAWSZE w internal RAM (atomiki w PSRAM nie działają
 *    na ESP32-S3 - instrukcja S32C1I nie jest wspierana dla PSRAM).
 *  - Tablica danych wg cfg->mem, wyrównana do 64 B pod esp_cache_msync.
 *  - Indeksy w ramkach, nie bajtach - z definicji wyrównanie do ramki.
 *  - Reguła pustej ramki: użyteczna pojemność = capacity_frames - 1.
 *  - Dla danych w PSRAM: cache sync (C2M przed publikacją write_frame,
 *    M2C przed zwróceniem wskaźnika z read_acquire), bo S3 nie ma
 *    sprzętowej spójności cache między rdzeniami.
 *  - Notyfikacje przez xTaskNotifyGive (nie semafory) - lżejsze, bez
 *    inwersji priorytetów.
 */

#include "abuf.h"
#include <stdatomic.h>
#include <string.h>

#if ABUF_STRICT_FRAME
#include <assert.h>
#endif

struct abuf_s {
  uint8_t *data;
  size_t allocated_bytes;   /* ile faktycznie zaalokowano*/
  uint32_t capacity_frames; /* fizyczna liczba ramek (z zawsze pustą) */
  uint32_t frame_size;      /* bajty na ramkę, stałe przez życie bufora */
  bool data_in_psram;       /* czy dane wymagają cache sync */

  /* Indeksy SPSC, atomowe. Producent modyfikuje write_frame,
   * konsument read_frame - żadnych wspólnych zapisów. */
  _Atomic uint32_t write_frame;
  _Atomic uint32_t read_frame;

  /* Zarejestrowane taski (0 = nikt nie czeka). uintptr_t zamiast void*
   * dla przenośności i uniknięcia problemów z _Atomic(void*) na niektórych
   * kompilatorach. */
  _Atomic uintptr_t reader_task;
  _Atomic uintptr_t writer_task;

  /* Liczniki diagnostyczne. Każdy zapisywany przez jedną stronę:
   *  - fr_written, fr_hwm, fr_overrun: tylko producent
   *  - fr_read, fr_underrun: tylko konsument
   * Wystarczy volatile (atomowość nie jest wymagana dla diagnostyki). */
  volatile uint64_t fr_written;
  volatile uint64_t fr_read;
  volatile uint32_t fr_hwm;
  volatile uint32_t fr_overrun;
  volatile uint32_t fr_underrun;

#if ABUF_STRICT_FRAME
  /* Debug-only śledzenie ostatniego acquire, do wykrycia
   * commit/release bez acquire. Nie kompilowane w release. */
  size_t debug_write_acquired;
  size_t debug_read_acquired;
#endif
};

/* ====================================================================
 * Helpery wewnętrzne
 * ==================================================================== */

static inline uint32_t used_frames(abuf_t b) {
  uint32_t w = atomic_load_explicit(&b->write_frame, memory_order_acquire);
  uint32_t r = atomic_load_explicit(&b->read_frame, memory_order_acquire);
  return (w - r + b->capacity_frames) % b->capacity_frames;
}

#if ABUF_USE_CACHE_MSYNC && ABUF_PLATFORM_ESP
static void cache_sync_c2m(abuf_t b, void *ptr, size_t size) {
  if (!b->data_in_psram || size == 0)
    return;
  uintptr_t addr = (uintptr_t)ptr;
  uintptr_t start = addr & ~(uintptr_t)(ABUF_CACHE_LINE - 1);
  uintptr_t end =
      (addr + size + ABUF_CACHE_LINE - 1) & ~(uintptr_t)(ABUF_CACHE_LINE - 1);
  esp_err_t err =
      esp_cache_msync((void *)start, end - start, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
  if (err != ESP_OK) {
    ABUF_LOGE("cache_msync C2M failed: %d", err);
  }
}

static void cache_sync_m2c(abuf_t b, void *ptr, size_t size) {
  if (!b->data_in_psram || size == 0)
    return;
  uintptr_t addr = (uintptr_t)ptr;
  uintptr_t start = addr & ~(uintptr_t)(ABUF_CACHE_LINE - 1);
  uintptr_t end =
      (addr + size + ABUF_CACHE_LINE - 1) & ~(uintptr_t)(ABUF_CACHE_LINE - 1);
  /* Dla M2C nie używamy UNALIGNED. Zakres jest już wyrównany. */
  esp_err_t err =
      esp_cache_msync((void *)start, end - start, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
  if (err != ESP_OK) {
    ABUF_LOGE("cache_msync M2C failed: %d", err);
  }
}
#else
#define cache_sync_c2m(b, ptr, size) ((void)0)
#define cache_sync_m2c(b, ptr, size) ((void)0)
#endif

/* ====================================================================
 * API: create / destroy
 * ==================================================================== */

abuf_err_t abuf_create(const abuf_cfg_t *cfg, abuf_t *out) {
  if (!cfg || !out)
    return ABUF_ERR_INVALID_ARG;
  if (cfg->frame_size == 0)
    return ABUF_ERR_INVALID_ARG;
  if (cfg->capacity_bytes < 2 * cfg->frame_size)
    return ABUF_ERR_TOO_SMALL;
  if (cfg->mem > ABUF_MEM_DMA)
    return ABUF_ERR_INVALID_ARG;

  uint32_t capacity_frames = cfg->capacity_bytes / cfg->frame_size;
  size_t data_size = (size_t)capacity_frames * cfg->frame_size;
  /* Pad do linii cache, żeby msync mógł operować na pełnych liniach
   * bez wychodzenia poza alokację. */
  size_t padded_size =
      (data_size + ABUF_CACHE_LINE - 1) & ~((size_t)ABUF_CACHE_LINE - 1);

#if ABUF_PLATFORM_ESP
  /* Struktura kontrolna ZAWSZE w internal RAM - atomiki w PSRAM nie działają.
   */
  abuf_t b =
      heap_caps_calloc(1, sizeof(*b), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
  abuf_t b = calloc(1, sizeof(*b));
#endif
  if (!b)
    return ABUF_ERR_NO_MEM;

  b->allocated_bytes = padded_size;
  b->capacity_frames = capacity_frames;
  b->frame_size = cfg->frame_size;

#if ABUF_PLATFORM_ESP
  /* Wybierz caps na podstawie cfg->mem - JEDEN switch, JEDNA alokacja. */
  uint32_t caps;
  switch (cfg->mem) {
  case ABUF_MEM_PSRAM:
    caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    b->data_in_psram = true;
    break;
  case ABUF_MEM_DMA:
    caps = MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    b->data_in_psram = false; /* patrz komentarz w abuf.h */
    break;
  case ABUF_MEM_INTERNAL:
  default:
    caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    b->data_in_psram = false;
    break;
  }
  b->data = heap_caps_aligned_alloc(ABUF_CACHE_LINE, padded_size, caps);
  if (!b->data) {
    heap_caps_free(b);
    return ABUF_ERR_NO_MEM;
  }
#else
  (void)cfg->mem;
  b->data_in_psram = false;
  b->data = malloc(padded_size);
  if (!b->data) {
    free(b);
    return ABUF_ERR_NO_MEM;
  }
#endif

  atomic_init(&b->write_frame, 0);
  atomic_init(&b->read_frame, 0);
  atomic_init(&b->reader_task, (uintptr_t)0);
  atomic_init(&b->writer_task, (uintptr_t)0);

  *out = b;
  return ABUF_OK;
}

abuf_err_t abuf_reinit(abuf_t b, const abuf_cfg_t *cfg) {
  if (!b || !cfg)
    return ABUF_ERR_INVALID_ARG;
  if (cfg->frame_size == 0)
    return ABUF_ERR_INVALID_ARG;
  if (cfg->capacity_bytes < 2 * cfg->frame_size)
    return ABUF_ERR_TOO_SMALL;

  // Sprawdź, czy nikt nie czeka (zgodnie z @pre, ale dla bezpieczeństwa)
  if (atomic_load_explicit(&b->reader_task, memory_order_acquire) != 0 ||
      atomic_load_explicit(&b->writer_task, memory_order_acquire) != 0) {
    return ABUF_ERR_FAIL;
  }

  uint32_t new_capacity_frames = cfg->capacity_bytes / cfg->frame_size;
  size_t data_size = (size_t)new_capacity_frames * cfg->frame_size;
  size_t padded_size =
      (data_size + ABUF_CACHE_LINE - 1) & ~((size_t)ABUF_CACHE_LINE - 1);

  // KLUCZOWE: Nie alokujemy! Sprawdzamy, czy zmieści się w starym buforze.
  if (padded_size > b->allocated_bytes) {
    ABUF_LOGE("reinit: request %u B > allocated %u B", (unsigned)padded_size,
              (unsigned)b->allocated_bytes);
    return ABUF_ERR_NO_MEM;
  }

  // Aplikujemy nowe parametry
  b->capacity_frames = new_capacity_frames;
  b->frame_size = cfg->frame_size;

  // Zerujemy indeksy, bo zmienił się format (stare dane są bezużyteczne)
  atomic_store_explicit(&b->write_frame, 0, memory_order_release);
  atomic_store_explicit(&b->read_frame, 0, memory_order_release);

  // Zerujemy diagnostykę (bo to nowy utwór/format)
  b->fr_written = 0;
  b->fr_read = 0;
  b->fr_hwm = 0;
  b->fr_overrun = 0;
  b->fr_underrun = 0;

  return ABUF_OK;
}

abuf_err_t abuf_destroy(abuf_t b) {
  if (!b)
    return ABUF_ERR_INVALID_ARG;

  /* Sprawdź, czy nikt nie czeka - inaczej use-after-free. */
  if (atomic_load_explicit(&b->reader_task, memory_order_acquire) != 0 ||
      atomic_load_explicit(&b->writer_task, memory_order_acquire) != 0) {
    return ABUF_ERR_FAIL;
  }

#if ABUF_PLATFORM_ESP
  heap_caps_free(b->data);
  heap_caps_free(b);
#else
  free(b->data);
  free(b);
#endif
  return ABUF_OK;
}

/* ====================================================================
 * API: producent
 * ==================================================================== */

abuf_err_t abuf_write_acquire(abuf_t b, void **ptr, size_t max_bytes,
                              size_t *acquired) {
  if (!b || !acquired)
    return ABUF_ERR_INVALID_ARG;

  uint32_t w = atomic_load_explicit(&b->write_frame, memory_order_relaxed);
  uint32_t r = atomic_load_explicit(&b->read_frame, memory_order_acquire);

  uint32_t used = (w - r + b->capacity_frames) % b->capacity_frames;
  uint32_t free_frames = b->capacity_frames - 1 - used; /* -1: pusta ramka */

  /* Ciągłe miejsce od w do końca (lub do r, gdy w >= r). */
  uint32_t contig;
  if (w < r) {
    contig = r - w;
  } else {
    contig = b->capacity_frames - w;
  }
  if (contig > free_frames)
    contig = free_frames;

  uint32_t max_frames = (uint32_t)(max_bytes / b->frame_size);
  if (contig > max_frames)
    contig = max_frames;

  if (contig == 0) {
    *acquired = 0;
    return ABUF_OK;
  }

  if (ptr)
    *ptr = b->data + (size_t)w * b->frame_size;
  *acquired = (size_t)contig * b->frame_size;

#if ABUF_STRICT_FRAME
  b->debug_write_acquired = *acquired;
#endif
  return ABUF_OK;
}

abuf_err_t abuf_write_commit(abuf_t b, size_t bytes) {
  if (!b)
    return ABUF_ERR_INVALID_ARG;
  if (bytes % b->frame_size != 0)
    return ABUF_ERR_INVALID_ARG;

  if (bytes == 0) {
#if ABUF_STRICT_FRAME
    b->debug_write_acquired = 0;
#endif
    return ABUF_OK;
  }

#if ABUF_STRICT_FRAME
  if (bytes > b->debug_write_acquired) {
    ABUF_LOGW("write_commit: bytes=%u > acquired=%u (contract violation; "
              "UB in release)",
              (unsigned)bytes, (unsigned)b->debug_write_acquired);
  }
  b->debug_write_acquired = 0;
#endif

  uint32_t w = atomic_load_explicit(&b->write_frame, memory_order_relaxed);
  uint32_t r = atomic_load_explicit(&b->read_frame, memory_order_acquire);
  uint32_t frames = (uint32_t)(bytes / b->frame_size);

  /* Cache sync PRZED publikacją indeksu - inaczej konsument mógłby
   * zobaczyć nowy write_frame, ale stare dane w PSRAM. */
  cache_sync_c2m(b, b->data + (size_t)w * b->frame_size, bytes);

  uint32_t new_w = (w + frames) % b->capacity_frames;

  /* Diag: hwm i written - tylko producent, bez atomików. */
  b->fr_written += frames;
  uint32_t fill_after = (new_w - r + b->capacity_frames) % b->capacity_frames;
  if (fill_after > b->fr_hwm)
    b->fr_hwm = fill_after;

  /* Publish - release gwarantuje, że cache sync i fr_written są widoczne
   * przed nowym write_frame. */
  atomic_store_explicit(&b->write_frame, new_w, memory_order_release);

  /* Wake reader jeśli czeka. */
  uintptr_t rt = atomic_load_explicit(&b->reader_task, memory_order_acquire);
  if (rt) {
    xTaskNotifyGive((TaskHandle_t)rt);
  }
  return ABUF_OK;
}

/* ====================================================================
 * API: konsument
 * ==================================================================== */

abuf_err_t abuf_read_acquire(abuf_t b, void **ptr, size_t max_bytes,
                             size_t *acquired) {
  if (!b || !acquired)
    return ABUF_ERR_INVALID_ARG;

  uint32_t w = atomic_load_explicit(&b->write_frame, memory_order_acquire);
  uint32_t r = atomic_load_explicit(&b->read_frame, memory_order_relaxed);

  /* Ciągłe dane od r do w (lub do końca bufora). */
  uint32_t contig;
  if (w >= r) {
    contig = w - r;
  } else {
    contig = b->capacity_frames - r;
  }

  uint32_t max_frames = (uint32_t)(max_bytes / b->frame_size);
  if (contig > max_frames)
    contig = max_frames;

  if (contig == 0) {
    *acquired = 0;
    return ABUF_OK;
  }

  void *p = b->data + (size_t)r * b->frame_size;
  *acquired = (size_t)contig * b->frame_size;

  /* Cache invalidate PRZED zwróceniem wskaźnika - konsument musi widzieć
   * dane z PSRAM, nie z własnego (potencjalnie starego) cache. */
  cache_sync_m2c(b, p, *acquired);

  if (ptr)
    *ptr = p;

#if ABUF_STRICT_FRAME
  b->debug_read_acquired = *acquired;
#endif
  return ABUF_OK;
}

abuf_err_t abuf_read_release(abuf_t b, size_t bytes) {
  if (!b)
    return ABUF_ERR_INVALID_ARG;
  if (bytes % b->frame_size != 0)
    return ABUF_ERR_INVALID_ARG;

  if (bytes == 0) {
#if ABUF_STRICT_FRAME
    b->debug_read_acquired = 0;
#endif
    return ABUF_OK;
  }

#if ABUF_STRICT_FRAME
  if (bytes > b->debug_read_acquired) {
    ABUF_LOGW("read_release: bytes=%u > acquired=%u (contract violation; "
              "UB in release)",
              (unsigned)bytes, (unsigned)b->debug_read_acquired);
  }
  b->debug_read_acquired = 0;
#endif

  uint32_t r = atomic_load_explicit(&b->read_frame, memory_order_relaxed);
  uint32_t frames = (uint32_t)(bytes / b->frame_size);
  uint32_t new_r = (r + frames) % b->capacity_frames;

  b->fr_read += frames;

  atomic_store_explicit(&b->read_frame, new_r, memory_order_release);

  uintptr_t wt = atomic_load_explicit(&b->writer_task, memory_order_acquire);
  if (wt) {
    xTaskNotifyGive((TaskHandle_t)wt);
  }
  return ABUF_OK;
}

/* ====================================================================
 * API: introspekcja
 * ==================================================================== */

abuf_err_t abuf_fill(abuf_t b, size_t *fill) {
  if (!b || !fill)
    return ABUF_ERR_INVALID_ARG;
  *fill = (size_t)used_frames(b) * b->frame_size;
  return ABUF_OK;
}

abuf_err_t abuf_space(abuf_t b, size_t *space) {
  if (!b || !space)
    return ABUF_ERR_INVALID_ARG;
  uint32_t used = used_frames(b);
  uint32_t free_frames = b->capacity_frames - 1 - used;
  *space = (size_t)free_frames * b->frame_size;
  return ABUF_OK;
}

abuf_err_t abuf_capacity(abuf_t b, size_t *cap) {
  if (!b || !cap)
    return ABUF_ERR_INVALID_ARG;
  *cap = (size_t)b->capacity_frames * b->frame_size;
  return ABUF_OK;
}

abuf_err_t abuf_frame_size(abuf_t b, uint32_t *out) {
  if (!b || !out)
    return ABUF_ERR_INVALID_ARG;
  *out = b->frame_size;
  return ABUF_OK;
}

/* ====================================================================
 * API: wait (tylko FreeRTOS)
 * ==================================================================== */

#ifdef ABUF_USE_FREERTOS

bool abuf_wait_data(abuf_t b, uint32_t timeout_ms) {
  if (!b)
    return false;

  /* Fast path */
  if (used_frames(b) > 0)
    return true;

  TaskHandle_t me = xTaskGetCurrentTaskHandle();
  atomic_store_explicit(&b->reader_task, (uintptr_t)me, memory_order_release);

  /* Re-check po rejestracji - producent mógł zapisać w międzyczasie. */
  if (used_frames(b) > 0) {
    atomic_store_explicit(&b->reader_task, (uintptr_t)0, memory_order_release);
    return true;
  }

  uint32_t notif;
  BaseType_t ok = xTaskNotifyWait(0, 0, &notif, pdMS_TO_TICKS(timeout_ms));

  atomic_store_explicit(&b->reader_task, (uintptr_t)0, memory_order_release);
  return ok == pdTRUE;
}

bool abuf_wait_space(abuf_t b, uint32_t timeout_ms) {
  if (!b)
    return false;

  size_t free_bytes;
  abuf_space(b, &free_bytes);
  if (free_bytes > 0)
    return true;

  TaskHandle_t me = xTaskGetCurrentTaskHandle();
  atomic_store_explicit(&b->writer_task, (uintptr_t)me, memory_order_release);

  abuf_space(b, &free_bytes);
  if (free_bytes > 0) {
    atomic_store_explicit(&b->writer_task, (uintptr_t)0, memory_order_release);
    return true;
  }

  uint32_t notif;
  BaseType_t ok = xTaskNotifyWait(0, 0, &notif, pdMS_TO_TICKS(timeout_ms));

  atomic_store_explicit(&b->writer_task, (uintptr_t)0, memory_order_release);
  return ok == pdTRUE;
}

#endif /* ABUF_USE_FREERTOS */

/* ====================================================================
 * API: warianty kopiujące
 * ==================================================================== */

#ifdef ABUF_MEMCPY_VARIANT

abuf_err_t abuf_write(abuf_t b, const void *src, size_t bytes,
                      size_t *written) {
  if (!b || !src || !written)
    return ABUF_ERR_INVALID_ARG;
  if (bytes % b->frame_size != 0)
    return ABUF_ERR_INVALID_ARG;

  *written = 0;
  const uint8_t *s = (const uint8_t *)src;

  while (*written < bytes) {
    void *dst;
    size_t acquired;
    abuf_write_acquire(b, &dst, bytes - *written, &acquired);
    if (acquired == 0)
      break;
    memcpy(dst, s + *written, acquired);
    abuf_write_commit(b, acquired);
    *written += acquired;
  }

  if (*written < bytes) {
    b->fr_overrun += (uint32_t)((bytes - *written) / b->frame_size);
  }
  return ABUF_OK;
}

abuf_err_t abuf_read(abuf_t b, void *dst, size_t bytes, size_t *read) {
  if (!b || !dst || !read)
    return ABUF_ERR_INVALID_ARG;
  if (bytes % b->frame_size != 0)
    return ABUF_ERR_INVALID_ARG;

  *read = 0;
  uint8_t *d = (uint8_t *)dst;

  while (*read < bytes) {
    void *src;
    size_t acquired;
    abuf_read_acquire(b, &src, bytes - *read, &acquired);
    if (acquired == 0)
      break;
    memcpy(d + *read, src, acquired);
    abuf_read_release(b, acquired);
    *read += acquired;
  }

  if (*read < bytes) {
    b->fr_underrun += (uint32_t)((bytes - *read) / b->frame_size);
  }
  return ABUF_OK;
}

#endif /* ABUF_MEMCPY_VARIANT */

/* ====================================================================
 * API: flush / diag / err
 * ==================================================================== */

abuf_err_t abuf_flush(abuf_t b) {
  if (!b)
    return ABUF_ERR_INVALID_ARG;
  /* PRECONDITION: oba taski zatrzymane. Bezpieczne tylko wtedy. */
  uint32_t w = atomic_load_explicit(&b->write_frame, memory_order_acquire);
  atomic_store_explicit(&b->read_frame, w, memory_order_release);
  return ABUF_OK;
}

abuf_err_t abuf_get_diag(abuf_t b, abuf_diag_t *out) {
  if (!b || !out)
    return ABUF_ERR_INVALID_ARG;

  out->fr_size = b->frame_size;
  out->fr_capacity = b->capacity_frames;
  out->fr_fill = used_frames(b);
  out->fr_hwm = b->fr_hwm;
  out->fr_overrun = b->fr_overrun;
  out->fr_underrun = b->fr_underrun;
  out->fr_written = b->fr_written;
  out->fr_read = b->fr_read;
  return ABUF_OK;
}

abuf_err_t abuf_reset_diag(abuf_t b) {
  if (!b)
    return ABUF_ERR_INVALID_ARG;
  b->fr_written = 0;
  b->fr_read = 0;
  b->fr_hwm = 0;
  b->fr_overrun = 0;
  b->fr_underrun = 0;
  return ABUF_OK;
}

const char *abuf_err_to_str(abuf_err_t err) {
  switch (err) {
  case ABUF_OK:
    return "OK";
  case ABUF_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case ABUF_ERR_NO_MEM:
    return "NO_MEM";
  case ABUF_ERR_TOO_SMALL:
    return "TOO_SMALL";
  case ABUF_ERR_FAIL:
    return "FAIL";
  default:
    return "UNKNOWN";
  }
}