/**
 * @file asrc_tcp.h
 * @brief Klient TCP audio w modelu PULL (GCHK/DCHK) dla komponentu PIPE.
 */

#ifndef ASRC_TCP_H
#define ASRC_TCP_H

#include "asrc_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Stałe protokołu sieciowego (Big-Endian / Network Byte Order)
 * ============================================================================
 */

#define ASRC_TCP_REQ_MAGIC 0x4743484BUL    /**< "GCHK" */
#define ASRC_TCP_RESP_MAGIC 0x4443484BUL   /**< "DCHK" */
#define ASRC_TCP_RESP_ERR_LEN 0xFFFFFFFFUL /**< Sygnalizacja błędu serwera */

#define ASRC_TCP_REQ_HDR_BYTES 12U
#define ASRC_TCP_RESP_HDR_BYTES 8U

/* ============================================================================
 * Kody statusu, uchwyty i tablica operacji I/O
 * ============================================================================
 */

typedef enum {
  ASRC_TCP_OK = 0,
  ASRC_TCP_ERR_ARG = -1,
  ASRC_TCP_ERR_STATE = -2,
  ASRC_TCP_ERR_NO_MEM = -3,
  ASRC_TCP_ERR_NET = -4,
  ASRC_TCP_ERR_TIMEOUT = -5,
  ASRC_TCP_ERR_PROTO = -6,
  ASRC_TCP_ERR_ABORTED = -7,
} asrc_tcp_err_t;

/** Nieprzezroczysty uchwyt klienta TCP audio */
typedef struct asrc_tcp_ctx *asrc_tcp_t;

/** Statyczny obszar pamięci dla instancji klienta (zero alokacji w SRAM) */
typedef struct {
  _Alignas(8) uint8_t opaque[256];
} asrc_tcp_handle_storage_t;

/** Tablica operacji strumieniowych podpinana przez warstwę PIPE */
typedef struct {
  bool (*open)(void *ctx);
  bool (*read)(void *ctx, void *dst, size_t max_len, size_t *out_got,
               bool *out_eos);
  void (*close)(void *ctx);
} asrc_tcp_ops_t;

/* ============================================================================
 * Konfiguracja i diagnostyka
 * ============================================================================
 */

typedef struct {
  const char *host;     /**< Opcjonalny domyślny IPv4 serwera; może być NULL */
  uint16_t port;        /**< Opcjonalny domyślny port TCP serwera; może być 0 */
  uint32_t chunk_bytes; /**< Rozmiar bloku GCHK [1024..65536]; 0 = 16 KB */
  uint8_t *chunk_buf;   /**< Opcjonalny bufor zewnętrzny >= chunk_bytes;
                             NULL = wewnętrzna alokacja w PSRAM */
  uint32_t connect_timeout_ms; /**< Timeout połączenia TCP (0 = 3000 ms) */
  uint32_t chunk_timeout_ms;  /**< Timeout odebrania bloku DCHK (0 = 2000 ms) */
  uint32_t poll_step_ms;      /**< Kwant sprawdzania abort (0 = 50 ms) */
  uint32_t frame_align_bytes; /**< Wyrównanie odczytu dla raw PCM; 0 = brak */
} asrc_tcp_cfg_t;

typedef struct {
  uint64_t rx_bytes;
  uint64_t tx_bytes;
  uint32_t chunks_requested;
  uint32_t chunks_completed;
  uint32_t short_chunks;
  uint32_t timeout_cnt;
  uint32_t proto_err_cnt;
  uint32_t sock_err_cnt;
  uint32_t last_rtt_ms;
  uint32_t max_rtt_ms;
  uint32_t current_offset;
  bool is_connected;
} asrc_tcp_diag_t;

/* ============================================================================
 * API cyklu życia, sterowania i diagnostyki
 * ============================================================================
 */

asrc_tcp_err_t asrc_tcp_init(asrc_tcp_handle_storage_t *storage,
                             const asrc_tcp_cfg_t *cfg, asrc_tcp_t *out_src);

void asrc_tcp_deinit(asrc_tcp_t src);

asrc_tcp_err_t asrc_tcp_set_target(asrc_tcp_t src, const char *host,
                                   uint16_t port, uint32_t total_bytes,
                                   uint32_t start_offset);

void asrc_tcp_abort(asrc_tcp_t src);

void asrc_tcp_clear_abort(asrc_tcp_t src);

asrc_tcp_err_t asrc_tcp_seek(asrc_tcp_t src, uint32_t byte_offset);

const asrc_tcp_ops_t *asrc_tcp_get_ops(void);

asrc_tcp_diag_t asrc_tcp_get_diag(asrc_tcp_t src);

void asrc_tcp_reset_diag(asrc_tcp_t src);

const char *asrc_tcp_err_to_str(asrc_tcp_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* ASRC_TCP_H */