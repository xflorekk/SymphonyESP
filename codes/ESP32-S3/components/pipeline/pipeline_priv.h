/**
 * @file pipeline_priv.h
 * @brief Prywatne struktury i kontrakty wewnętrzne komponentu pipeline.
 *
 * @details
 * Plik znajduje się poza katalogiem include/ (PRIV_INCLUDE_DIRS "."),
 * dzięki czemu pozostaje całkowicie niewidoczny dla modułów zewnętrznych.
 *
 * Architektura komunikacji wewnątrz komponentu:
 *  - Z góry w dół (CTRL -> IN / DEC / OUT): wywołania funkcyjne
 *    pipe_*_start(), pipe_stages_stop_all(), pipe_stages_shutdown()
 *    hermetyzujące synchronizację na grupie zdarzeń (stage_eg).
 *  - Z dołu do góry (IN / DEC / OUT -> CTRL): pojedynczy callback
 *    p->on_stage_evt(p, &evt), przez który etapy robocze zgłaszają
 *    zdarzenia asynchroniczne bez znajomości kolejki komend kontrolera.
 */

#ifndef PIPELINE_PRIV_H
#define PIPELINE_PRIV_H

#include "pipeline.h"

#include <esp_heap_caps.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ====================================================================
 * 1. Zdarzenia zgłaszane przez etapy robocze do kontrolera (on_stage_evt)
 * ==================================================================== */

typedef enum {
  PIPE_STAGE_EVT_PREBUF_DONE =
      0, /*!< IN: zgromadzono prebuffer_bytes lub EOS. */
  PIPE_STAGE_EVT_FORMAT_CHANGED, /*!< DEC: wykryto nowe parametry PCM. */
  PIPE_STAGE_EVT_PLAYBACK_DONE,  /*!< OUT: opróżniono buf_pcm po EOS. */
  PIPE_STAGE_EVT_SRC_ERROR,      /*!< IN: błąd krytyczny odczytu ze źródła. */
  PIPE_STAGE_EVT_DEC_ERROR,      /*!< DEC: błąd krytyczny dekodera audio. */
} pipe_stage_evt_type_t;

typedef struct {
  pipe_stage_evt_type_t type; /*!< Typ zdarzenia z etapu roboczego. */
  adec_info_t info;   /*!< Nowy format (dla PIPE_STAGE_EVT_FORMAT_CHANGED). */
  pipeline_err_t err; /*!< Kod błędu (dla *_ERROR). */
} pipe_stage_evt_t;

/**
 * @brief Callback rejestrowany przez pipeline.c (ctrl_task).
 *
 * @param[in] p   Uchwyt potoku.
 * @param[in] evt Wskaźnik na opis zdarzenia. Nie może być NULL.
 *
 * @note Wywoływany z kontekstu wątków roboczych (IN / DEC / OUT).
 *       Implementacja w pipeline.c jedynie kolejkuje zdarzenie dla ctrl_task
 *       i natychmiast wraca, unikając zakleszczeń.
 */
typedef void (*pipe_stage_evt_cb_t)(pipeline_t p, const pipe_stage_evt_t *evt);

/* ====================================================================
 * 2. Główna struktura kontrolna potoku (internal SRAM)
 * ==================================================================== */

struct pipeline_s {
  /* Konfiguracja użytkownika */
  size_t cmp_buf_bytes;
  size_t pcm_buf_bytes;
  size_t prebuffer_bytes;
  pipeline_event_cb_t event_cb;
  void *event_user_ctx;

  /* Zasoby przetwarzania audio (tworzone i niszczone przez pipeline) */
  ai2s_t i2s_tx;  /*!< Wyjście sprzętowe I2S TX. */
  abuf_t buf_cmp; /*!< Bufor danych skompresowanych (PSRAM). */
  abuf_t buf_pcm; /*!< Bufor zdekodowanych próbek PCM (PSRAM). */
  adec_t dec;     /*!< Instancja dekodera audio. */
  uint8_t
      *seam_buf; /*!< Bufor sklejania granicy pierścienia buf_cmp (PSRAM). */

  /* Kontekst aktywnego strumienia (modyfikowany wyłącznie przez ctrl_task) */
  pipeline_src_cfg_t cur_src;
  bool src_opened;
  adec_info_t cur_info;

  /* Flagi przepływu danych między etapami IN -> DEC -> OUT */
  _Atomic pipeline_state_t state;
  _Atomic bool input_eos;  /*!< IN zakończył pobieranie danych ze źródła. */
  _Atomic bool decode_eos; /*!< DEC wypchnął ostatnią ramkę do buf_pcm. */
  _Atomic bool
      prebuf_ready; /*!< Osiągnięto próg prebuffer_bytes lub input_eos. */

  /* Liczniki diagnostyczne potoku */
  uint32_t tracks_played;         /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t eos_cnt;               /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t src_err_cnt;           /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t dec_err_cnt;           /*!< Aktualizowane wyłącznie w ctrl_task. */
  _Atomic uint32_t pcm_underruns; /*!< Aktualizowane przez output_task. */

  /* Callback zwrotny z etapów roboczych do ctrl_task */
  pipe_stage_evt_cb_t on_stage_evt;

  /* Prymitywy FreeRTOS */
  SemaphoreHandle_t api_mutex; /*!< Serializuje równoległe wywołania API. */
  SemaphoreHandle_t
      cmd_ack_sem;         /*!< Potwierdzenie wykonania komendy z ctrl_task. */
  QueueHandle_t msg_queue; /*!< Kolejka poleceń i zdarzeń dla ctrl_task. */
  EventGroupHandle_t stage_eg; /*!< Grupa zdarzeń synchronizująca IN/DEC/OUT. */

  TaskHandle_t ctrl_task_h;
  TaskHandle_t in_task_h;
  TaskHandle_t dec_task_h;
  TaskHandle_t out_task_h;
};

/* ====================================================================
 * 3. Kontrakt etapów roboczych (implementowane w pipeline_in/dec/out.c)
 * ==================================================================== */

/**
 * @brief Funkcje wejścia statycznych tasków roboczych FreeRTOS.
 * @param[in] arg Wskaźnik na instancję potoku (pipeline_t).
 */
void pipe_in_task(void *arg);
void pipe_dec_task(void *arg);
void pipe_out_task(void *arg);

/**
 * @brief Uruchamia etap IN (pobieranie danych ze źródła do abuf).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap IN jest zaparkowany, cur_src jest poprawnie otwarte.
 * @post Etap IN rozpoczyna cykliczny odczyt ze źródła.
 */
void pipe_in_start(pipeline_t p);

/**
 * @brief Uruchamia etap DEC (dekodowanie buf_cmp -> buf_pcm).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap DEC jest zaparkowany, cur_src.is_raw_pcm == false.
 * @post Etap DEC rozpoczyna dekodowanie strumienia z buf_cmp.
 */
void pipe_dec_start(pipeline_t p);

/**
 * @brief Uruchamia etap OUT (wysyłanie ramek PCM z buf_pcm do ai2s_tx).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap OUT jest zaparkowany, ai2s_tx jest włączone.
 * @post Etap OUT rozpoczyna podawanie próbek PCM do sprzętu I2S.
 */
void pipe_out_start(pipeline_t p);

/**
 * @brief Równolegle zatrzymuje i parkuje wszystkie trzy etapy (IN, DEC, OUT).
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na potwierdzenie ACK
 *                       ze wszystkich trzech tasków.
 * @return true, jeśli wszystkie trzy etapy potwierdziły zaparkowanie;
 *         false w przypadku przekroczenia czasu oczekiwania.
 *
 * @post Po zwróceniu true żaden z tasków roboczych nie korzysta z buf_cmp,
 *       buf_pcm, dec, i2s_tx ani cur_src — można je bezpiecznie wyczyścić
 *       i zrekonfigurować.
 */
bool pipe_stages_stop_all(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Chwilowo wstrzymuje sam etap OUT na czas rekonfiguracji I2S w locie.
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na zaparkowanie OUT.
 * @return true, jeśli etap OUT wstrzymał zapisy do ai2s_tx.
 *
 * @note Wywoływane wyłącznie przez pipeline_dec.c przy obsłudze
 *       ADEC_ERR_FORMAT_CHANGED przed wywołaniem ai2s_disable()/reconfig().
 */
bool pipe_out_hold(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Zwalnia wstrzymanie etapu OUT po zakończeniu rekonfiguracji I2S.
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Wcześniej wywołano pipe_out_hold(), a ai2s_tx jest ponownie włączone.
 */
void pipe_out_release(pipeline_t p);

/**
 * @brief Trwale kończy pętle wszystkich trzech statycznych tasków roboczych
 *        przed zwolnieniem zasobów w pipeline_destroy().
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na wyjście tasków.
 * @return true, jeśli wszystkie trzy taski zakończyły działanie.
 */
bool pipe_stages_shutdown(pipeline_t p, uint32_t timeout_ms);

/* ====================================================================
 * 4. Kontrakty etapów roboczych (implementowane w pipeline_in/dec/out.c)
 * ==================================================================== */

/* --------------------------------------------------------------------
 * Etap IN (pipeline_in.c) — pobieranie danych ze źródła (CPU 0)
 * -------------------------------------------------------------------- */

/**
 * @brief Punkt wejścia statycznego taska FreeRTOS dla etapu IN.
 *
 * @param[in] arg Wskaźnik na instancję potoku (pipeline_t). Nie może być NULL.
 *
 * @details
 * W pętli głównej:
 *  - Gdy !PIPE_BIT_IN_RUN i !PIPE_BIT_SHUTDOWN: zgłasza PIPE_BIT_IN_ACK_STOP
 *    i usypia na p->stage_eg bez dotykania cur_src ani buforów abuf.
 *  - Gdy PIPE_BIT_IN_RUN: pobiera dane przez cur_src.ops->read() zero-copy
 *    prosto do okna abuf_write_acquire() (w buf_cmp dla strumieni
 *    skompresowanych lub w buf_pcm gdy cur_src.is_raw_pcm == true).
 *  - Po zgromadzeniu prebuffer_bytes lub wykryciu EOS ustawia prebuf_ready
 *    i zgłasza PIPE_STAGE_EVT_PREBUF_DONE przez p->on_stage_evt.
 *  - Przy EOS ustawia p->input_eos = true, czyści PIPE_BIT_IN_RUN i parkuje.
 *  - Przy błędzie read() czyści PIPE_BIT_IN_RUN, parkuje i zgłasza
 *    PIPE_STAGE_EVT_SRC_ERROR.
 *  - Przy PIPE_BIT_SHUTDOWN: ustawia PIPE_BIT_IN_ACK_EXIT i wywołuje
 *    vTaskDelete(NULL).
 */
void pipe_in_task(void *arg);

/**
 * @brief Uruchamia lub wznawia etap IN.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @pre  Etap IN jest zaparkowany (!PIPE_BIT_IN_RUN), p->src_opened == true,
 *       a bufor docelowy (buf_cmp lub buf_pcm) jest gotowy do zapisu.
 * @post Wyczyszczony bit PIPE_BIT_IN_ACK_STOP, ustawiony PIPE_BIT_IN_RUN;
 *       task IN rozpoczyna cykliczny odczyt ze źródła.
 *
 * @note Wywoływane wyłącznie przez ctrl_task (pipeline.c).
 */
void pipe_in_start(pipeline_t p);

/**
 * @brief Wysyła nieblokujące żądanie zaparkowania etapu IN.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @post Wyczyszczony bit PIPE_BIT_IN_RUN. Task IN dokończy bieżące wywołanie
 *       cur_src.ops->read() (ograniczone przez SO_RCVTIMEO / timeout I2S),
 *       po czym ustawi PIPE_BIT_IN_ACK_STOP.
 *
 * @note Funkcja nie czeka na zaparkowanie — potwierdzenie odbiera
 *       pipe_stages_stop_all().
 */
void pipe_in_stop_req(pipeline_t p);

/* --------------------------------------------------------------------
 * Etap DEC (pipeline_dec.c) — dekodowanie strumienia (CPU 1)
 * -------------------------------------------------------------------- */

/**
 * @brief Punkt wejścia statycznego taska FreeRTOS dla etapu DEC.
 *
 * @param[in] arg Wskaźnik na instancję potoku (pipeline_t). Nie może być NULL.
 *
 * @details
 * W pętli głównej:
 *  - Gdy !PIPE_BIT_DEC_RUN i !PIPE_BIT_SHUTDOWN: zgłasza PIPE_BIT_DEC_ACK_STOP
 *    i usypia na p->stage_eg bez dotykania buf_cmp, buf_pcm ani p->dec.
 *  - Gdy PIPE_BIT_DEC_RUN: pobiera ciągły blok z buf_cmp i dekoduje go
 *    przez adec_decode() wprost do okna abuf_write_wrap() w buf_pcm.
 *  - Jeśli skompresowana ramka jest rozcięta na fizycznej granicy pierścienia
 *    buf_cmp (consumed == 0 && produced == 0 na końcu tablicy), skleja
 *    jedną ramkę w p->seam_buf i dekoduje ją bez utraty danych.
 *  - Przy ADEC_ERR_FORMAT_CHANGED: czeka na opróżnienie buf_pcm, wstrzymuje
 *    etap OUT przez pipe_out_hold(), wykonuje abuf_reinit(buf_pcm) oraz
 *    ai2s_disable() -> ai2s_reconfig() -> ai2s_enable(), zatwierdza pierwszą
 *    ramkę nowego utworu, zwalnia pipe_out_release() i zgłasza
 *    PIPE_STAGE_EVT_FORMAT_CHANGED przez p->on_stage_evt.
 *  - Gdy p->input_eos == true i buf_cmp jest pusty: ustawia p->decode_eos =
 *    true, czyści PIPE_BIT_DEC_RUN i parkuje.
 *  - Przy krytycznym błędzie dekodera: czyści PIPE_BIT_DEC_RUN, parkuje
 *    i zgłasza PIPE_STAGE_EVT_DEC_ERROR.
 *  - Przy PIPE_BIT_SHUTDOWN: ustawia PIPE_BIT_DEC_ACK_EXIT i wywołuje
 *    vTaskDelete(NULL).
 */
void pipe_dec_task(void *arg);

/**
 * @brief Uruchamia lub wznawia etap DEC.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @pre  Etap DEC jest zaparkowany (!PIPE_BIT_DEC_RUN),
 *       p->cur_src.is_raw_pcm == false, a p->dec jest zainicjalizowany.
 * @post Wyczyszczony bit PIPE_BIT_DEC_ACK_STOP, ustawiony PIPE_BIT_DEC_RUN;
 *       task DEC rozpoczyna dekodowanie danych z buf_cmp do buf_pcm.
 *
 * @note Wywoływane wyłącznie przez ctrl_task (pipeline.c).
 */
void pipe_dec_start(pipeline_t p);

/**
 * @brief Wysyła nieblokujące żądanie zaparkowania etapu DEC.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @post Wyczyszczony bit PIPE_BIT_DEC_RUN. Task DEC dokończy bieżącą ramkę
 *       adec_decode(), po czym ustawi PIPE_BIT_DEC_ACK_STOP.
 */
void pipe_dec_stop_req(pipeline_t p);

/* --------------------------------------------------------------------
 * Etap OUT (pipeline_out.c) — wyjście PCM do DMA I2S TX (CPU 1)
 * -------------------------------------------------------------------- */

/**
 * @brief Punkt wejścia statycznego taska FreeRTOS dla etapu OUT.
 *
 * @param[in] arg Wskaźnik na instancję potoku (pipeline_t). Nie może być NULL.
 *
 * @details
 * W pętli głównej:
 *  - Gdy !PIPE_BIT_OUT_RUN i !PIPE_BIT_SHUTDOWN: zgłasza PIPE_BIT_OUT_ACK_STOP
 *    i usypia na p->stage_eg bez dotykania buf_pcm ani p->i2s_tx.
 *  - Gdy ustawiony jest PIPE_BIT_OUT_HOLD: zgłasza PIPE_BIT_OUT_ACK_HOLD
 *    i czeka na zdjęcie blokady (bez wyłączania swojego stanu RUN).
 *  - Gdy PIPE_BIT_OUT_RUN: pobiera ciągły blok ramek z buf_pcm przez
 *    abuf_read_acquire() i przekazuje go do ai2s_write() (backpressure DMA).
 *  - Gdy buf_pcm jest pusty:
 *      * Jeśli koniec strumienia (p->decode_eos dla trybu skompresowanego
 *        lub p->input_eos dla is_raw_pcm == true): czyści PIPE_BIT_OUT_RUN,
 *        parkuje i zgłasza PIPE_STAGE_EVT_PLAYBACK_DONE przez p->on_stage_evt.
 *      * W przeciwnym razie inkrementuje p->pcm_underruns i czeka w
 *        abuf_wait_data(buf_pcm, PIPE_WAIT_TIMEOUT_MS).
 *  - Przy PIPE_BIT_SHUTDOWN: ustawia PIPE_BIT_OUT_ACK_EXIT i wywołuje
 *    vTaskDelete(NULL).
 */
void pipe_out_task(void *arg);

/**
 * @brief Uruchamia lub wznawia etap OUT.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @pre  Etap OUT jest zaparkowany (!PIPE_BIT_OUT_RUN), a p->i2s_tx jest
 *       włączone (ai2s_enable() zwróciło AI2S_OK).
 * @post Wyczyszczone bity PIPE_BIT_OUT_ACK_STOP, PIPE_BIT_OUT_HOLD oraz
 *       PIPE_BIT_OUT_ACK_HOLD; ustawiony bit PIPE_BIT_OUT_RUN.
 *
 * @note Wywoływane wyłącznie przez ctrl_task (pipeline.c).
 */
void pipe_out_start(pipeline_t p);

/**
 * @brief Wysyła nieblokujące żądanie zaparkowania etapu OUT.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @post Wyczyszczony bit PIPE_BIT_OUT_RUN. Task OUT dokończy bieżący transfer
 *       ai2s_write(), zwolni okno w buf_pcm i ustawi PIPE_BIT_OUT_ACK_STOP.
 */
void pipe_out_stop_req(pipeline_t p);

/**
 * @brief Chwilowo wstrzymuje zapisy etapu OUT do I2S TX na czas rekonfiguracji.
 *
 * @param[in] p          Uchwyt potoku. Nie może być NULL.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na potwierdzenie ACK_HOLD.
 *
 * @return true, jeśli etap OUT zaparkował w stanie HOLD i nie wykonuje
 *         już ai2s_write(); false przy przekroczeniu timeout_ms (np. gdy
 *         etap OUT nie był uruchomiony).
 *
 * @pre  Wywoływane wyłącznie przez pipe_dec_task() w trakcie obsługi
 *       ADEC_ERR_FORMAT_CHANGED, gdy buf_pcm jest już opróżniony.
 * @post Etap OUT czeka na wywołanie pipe_out_release(); można bezpiecznie
 *       wykonać abuf_reinit(buf_pcm) oraz ai2s_disable()/reconfig()/enable().
 */
bool pipe_out_hold(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Zwalnia blokadę HOLD etapu OUT po zakończeniu rekonfiguracji I2S.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @pre  Wcześniej wywołano pipe_out_hold(), a wyjście p->i2s_tx zostało
 *       ponownie włączone przez ai2s_enable().
 * @post Wyczyszczone bity PIPE_BIT_OUT_HOLD i PIPE_BIT_OUT_ACK_HOLD;
 *       task OUT wznawia pobieranie próbek z buf_pcm.
 */
void pipe_out_release(pipeline_t p);

/* --------------------------------------------------------------------
 * Operacje zbiorcze na wszystkich 3 etapach (implementowane w pipeline_out.c
 * lub dedykowanym bloku synchronizacji w jednym z plików etapów)
 * -------------------------------------------------------------------- */

/**
 * @brief Równolegle zatrzymuje i parkuje wszystkie trzy etapy (IN, DEC, OUT).
 *
 * @param[in] p          Uchwyt potoku. Nie może być NULL.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na komplet bitów
 *                       PIPE_BITS_ALL_STOPPED.
 *
 * @return true, jeśli wszystkie trzy taski potwierdziły zaparkowanie;
 *         false przy przekroczeniu timeout_ms.
 *
 * @post Po zwróceniu true żaden z tasków roboczych nie korzysta z buf_cmp,
 *       buf_pcm, p->dec, p->i2s_tx ani p->cur_src — można je bezpiecznie
 *       czyścić (abuf_flush) i rekonfigurować.
 */
bool pipe_stages_stop_all(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Trwale kończy pętle wszystkich trzech statycznych tasków roboczych
 *        przed zwolnieniem zasobów w pipeline_destroy().
 *
 * @param[in] p          Uchwyt potoku. Nie może być NULL.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na komplet bitów
 *                       PIPE_BITS_ALL_EXITED.
 *
 * @return true, jeśli wszystkie trzy taski wyszły ze swoich pętli głównych;
 *         false przy przekroczeniu timeout_ms.
 *
 * @pre  Wywoływane wyłącznie przez ctrl_task przy obsłudze
 *       PIPE_MSG_ENGINE_DESTROY, po uprzednim pipe_stages_stop_all().
 * @post Wszystkie 3 taski robocze wywołały vTaskDelete(NULL) i nie odwołują
 *       się już do pamięci struct pipeline_s.
 */
bool pipe_stages_shutdown(pipeline_t p, uint32_t timeout_ms);

#endif /* PIPELINE_PRIV_H */