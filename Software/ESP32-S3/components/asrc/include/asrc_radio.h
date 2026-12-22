/**
 * @file asrc_radio.h
 * @brief Klient radia internetowego HTTP / ICY (raw lwIP sockets) dla PIPE.
 *
 * @note Styl spójny z asrc_tcp.h: brak alokacji dynamicznej (malloc),
 *       statyczny storage, natychmiastowy abort() oraz odczyt zero-copy
 *       bezpośrednio do bufora docelowego (z wycinaniem bloków icy-metaint).
 */

#ifndef ASRC_RADIO_H
#define ASRC_RADIO_H

#include "asrc_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Flagi metadanych ICY
 * ============================================================================
 */

#define ASRC_RADIO_META_TITLE_SET (1U << 0)
#define ASRC_RADIO_META_ARTIST_SET (1U << 1)

/* ============================================================================
 * Kody statusu, typy, uchwyty i tablica operacji I/O
 * ============================================================================
 */

typedef enum {
  ASRC_RADIO_OK = 0,
  ASRC_RADIO_ERR_ARG = -1,
  ASRC_RADIO_ERR_STATE = -2,
  ASRC_RADIO_ERR_NO_MEM = -3,
  ASRC_RADIO_ERR_NET = -4,
  ASRC_RADIO_ERR_TIMEOUT = -5,
  ASRC_RADIO_ERR_PROTO = -6,
  ASRC_RADIO_ERR_UNSUPPORTED = -7,
  ASRC_RADIO_ERR_ABORTED = -8,
} asrc_radio_err_t;

typedef enum {
  ASRC_RADIO_CODEC_UNKNOWN = 0,
  ASRC_RADIO_CODEC_MP3,
  ASRC_RADIO_CODEC_AAC,
} asrc_radio_codec_t;

typedef struct {
  char title[ASRC_RADIO_META_MAX_LEN];
  char artist[ASRC_RADIO_META_MAX_LEN];
  uint8_t mask; /**< ASRC_RADIO_META_TITLE_SET | ASRC_RADIO_META_ARTIST_SET */
} asrc_radio_meta_t;

typedef struct {
  asrc_radio_codec_t codec;     /**< Wykryty z Content-Type */
  uint32_t sample_rate_hint;    /**< Informacyjny icy-sr (nie do ai2s!) */
  uint32_t bitrate_kbps;        /**< Informacyjny icy-br */
  uint32_t icy_metaint;         /**< Interwał metadanych w bajtach (0 = brak) */
  bool chunked;                 /**< Transfer-Encoding: chunked */
  char station_name[ASRC_RADIO_META_MAX_LEN]; /**< icy-name */
} asrc_radio_info_t;

typedef void (*asrc_radio_on_meta_cb_t)(void *user_ctx,
                                        const asrc_radio_meta_t *meta);

/** Nieprzezroczysty uchwyt klienta radia internetowego */
typedef struct asrc_radio_ctx *asrc_radio_t;

/** Statyczny obszar pamięci dla instancji klienta (zero malloc) */
typedef struct {
  _Alignas(8) uint8_t opaque[4096];
} asrc_radio_handle_storage_t;

/** Tablica operacji strumieniowych podpinana przez warstwę PIPE */
typedef struct {
  bool (*open)(void *ctx);
  bool (*read)(void *ctx, void *dst, size_t max_len, size_t *out_got,
               bool *out_eos);
  void (*close)(void *ctx);
} asrc_radio_ops_t;

/* ============================================================================
 * Konfiguracja i diagnostyka
 * ============================================================================
 */

typedef struct {
  uint32_t connect_timeout_ms; /**< 0 = ASRC_RADIO_DEFAULT_CONN_TMO_MS */
  uint32_t read_timeout_ms;    /**< 0 = ASRC_RADIO_DEFAULT_READ_TMO_MS */
  uint32_t poll_step_ms;       /**< 0 = ASRC_RADIO_DEFAULT_POLL_MS */
  uint8_t max_redirects;       /**< 0 = ASRC_RADIO_DEFAULT_MAX_REDIRECTS */
  asrc_radio_on_meta_cb_t on_meta; /**< Opcjonalny callback metadanych ICY */
  void *user_ctx;                  /**< Kontekst przekazywany do on_meta */
} asrc_radio_cfg_t;

typedef struct {
  uint64_t rx_bytes;
  uint64_t tx_bytes;
  uint64_t audio_bytes;
  uint32_t meta_events;
  uint32_t redirect_cnt;
  uint32_t timeout_cnt;
  uint32_t proto_err_cnt;
  uint32_t sock_err_cnt;
  bool is_connected;
} asrc_radio_diag_t;

/* ============================================================================
 * API cyklu życia, sterowania i diagnostyki
 * ============================================================================
 */

asrc_radio_err_t asrc_radio_init(asrc_radio_handle_storage_t *storage,
                                 const asrc_radio_cfg_t *cfg,
                                 asrc_radio_t *out_src);

void asrc_radio_deinit(asrc_radio_t src);

asrc_radio_err_t asrc_radio_set_url(asrc_radio_t src, const char *url);

asrc_radio_err_t asrc_radio_set_meta_cb(asrc_radio_t src,
                                        asrc_radio_on_meta_cb_t on_meta,
                                        void *user_ctx);

void asrc_radio_abort(asrc_radio_t src);

void asrc_radio_clear_abort(asrc_radio_t src);

asrc_radio_err_t asrc_radio_get_info(asrc_radio_t src,
                                     asrc_radio_info_t *out_info);

const asrc_radio_ops_t *asrc_radio_get_ops(void);

asrc_radio_diag_t asrc_radio_get_diag(asrc_radio_t src);

void asrc_radio_reset_diag(asrc_radio_t src);

const char *asrc_radio_err_to_str(asrc_radio_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* ASRC_RADIO_H */
