/**
 * @file abuf.h
 * @brief Bufor cykliczny SPSC (Single-Producer, Single-Consumer) dla audio.
 *
 * @details
 * Bufor lock-free, przeznaczony do przekazywania danych między dokładnie
 * jednym producentem a dokładnie jednym konsumentem. Indeksy zapisu i
 * odczytu są atomowe; nie używamy muteksów ani semaforów, więc nie ma
 * ryzyka inwersji priorytetów.
 *
 * Bufor operuje na RAMKACH (frames), nie na bajtach. Rozmiar ramki
 * (frame_size) jest stały przez cały czas życia bufora — zmiana formatu
 * audio wymaga zniszczenia i utworzenia bufora na nowo. Dzięki temu
 * każda operacja jest z definicji wyrównana do ramki i nie da się
 * zapisać połówki ramki stereo.
 *
 * Zawsze utrzymujemy co najmniej jedną wolną ramkę (reguła pustej
 * ramki), żeby stan "write == read" jednoznacznie oznaczał "pusto".
 * Użyteczna pojemność to capacity_frames - 1 ramek.
 */

#ifndef ABUF_H
#define ABUF_H

#include "abuf_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Uchwyt bufora (opaque).
 *
 * Struktura zdefiniowana tylko w abuf.c. Użytkownik nie ma dostępu do
 * pól — wyłącznie przez funkcje abuf_*.
 */
typedef struct abuf_s *abuf_t;

/**
 * @brief Kody błędów API bufora.
 */
typedef enum {
  ABUF_OK = 0,               /*!< Sukces. */
  ABUF_ERR_INVALID_ARG = -1, /*!< Nieprawidłowy argument (NULL, zły rozmiar). */
  ABUF_ERR_NO_MEM = -2,      /*!< Brak pamięci przy tworzeniu. */
  ABUF_ERR_TOO_SMALL = -3,   /*!< Pojemność za mała (< 2 ramki). */
  ABUF_ERR_FAIL = -4,        /*!< Operacja niemożliwa w obecnym stanie
                                  (np. destroy gdy task czeka). */
} abuf_err_t;

/**
 * @brief Wybór obszaru pamięci dla tablicy danych bufora.
 *
 * @note Struktura kontrolna bufora (struct abuf_s) jest ZAWSZE w
 *       wewnętrznym RAM — tylko tablica danych podlega wyborowi.
 */
typedef enum {
  ABUF_MEM_INTERNAL = 0, /*!< Wewnętrzny SRAM (domyślne, zawsze dostępne). */
  ABUF_MEM_PSRAM = 1,    /*!< PSRAM (wymaga CONFIG_SPIRAM). */
  ABUF_MEM_DMA = 2,      /*!< MALLOC_CAP_DMA. Na S3 obejmuje też PSRAM.
                              NIE jest wymagane dla i2s_channel_write —
                              sterownik sam kopiuje do wewnętrznych
                              buforów DMA. */
} abuf_mem_t;

/**
 * @brief Konfiguracja przy tworzeniu bufora.
 */
typedef struct {
  abuf_mem_t mem;          /*!< Gdzie alokować tablicę danych. */
  uint32_t capacity_bytes; /*!< Żądana pojemność w bajtach. */
  uint32_t frame_size;     /*!< Rozmiar ramki w bajtach (stały). */
} abuf_cfg_t;

/**
 * @brief Migawka diagnostyki bufora.
 *
 * @note Wszystkie pola fr_* są w RAMKACH, z wyjątkiem fr_size który
 *       jest w bajtach (to rozmiar jednej ramki).
 * @note To jest migawka, nie widok spójny. Pola są czytane w różnych
 *       momentach, mogą być wewnętrznie niespójne (np. fr_fill z
 *       jednego momentu, fr_written z innego).
 * @note fr_written / fr_read to liczniki 64-bitowe. Odczyt uint64_t
 *       na Xtensa (32-bit) NIE jest atomowy — może wystąpić rozdarcie,
 *       jeśli producent lub konsument aktualizuje je w trakcie odczytu.
 *       W praktyce dla diagnostyki to akceptowalne.
 */
typedef struct {
  uint32_t fr_size;     /*!< Rozmiar ramki w bajtach. */
  uint32_t fr_capacity; /*!< Pojemność fizyczna w ramkach (zawsze-empty). */
  uint32_t fr_fill;     /*!< Wypełnienie w ramkach (migawka). */
  uint32_t fr_hwm;      /*!< Maksymalne wypełnienie ever (w ramkach). */
  uint32_t fr_overrun;  /*!< Ramki odrzucone z powodu pełnego bufora. */
  uint32_t fr_underrun; /*!< Ramki, których zabrakło przy odczycie. */
  uint64_t fr_written;  /*!< Łącznie zapisane ramki (całe życie bufora). */
  uint64_t fr_read;     /*!< Łącznie odczytane ramki (całe życie bufora). */
} abuf_diag_t;

/**
 * @brief Tworzy bufor cykliczny SPSC.
 *
 * @param[in]  cfg Konfiguracja. Nie może być NULL.
 *                 - cfg->frame_size musi być > 0
 *                 - cfg->capacity_bytes musi być >= 2 * frame_size
 *                   (potrzebujemy min. 2 ramek, bo jedna zawsze zostaje pusta)
 * @param[out] out Wskaźnik na uchwyt. Nie może być NULL.
 *                 Po sukcesie *out != NULL. Po błędzie *out == NULL.
 *
 * @return
 *      - ABUF_OK              — bufor utworzony, *out ustawione
 *      - ABUF_ERR_INVALID_ARG — cfg == NULL, out == NULL, frame_size == 0
 *      - ABUF_ERR_TOO_SMALL   — capacity_bytes < 2 * frame_size
 *      - ABUF_ERR_NO_MEM      — alokacja nie powiodła się
 *
 * @post
 *      - fill == 0, space == capacity_bytes - frame_size
 *      - frame_size jest niezmienny przez całe życie bufora
 *        (nie ma settera; żeby zmienić, zniszcz i utwórz ponownie)
 *      - wszystkie liczniki diagnostyczne wyzerowane
 *      - żaden task nie jest zarejestrowany jako reader/writer
 *
 * @note capacity_bytes jest zaokrąglane W DÓŁ do wielokrotności
 *       frame_size. Np. capacity=1000, frame=3 → realnie 333 ramki,
 *       999 bajtów użyteczne.
 *
 * @note Wołający jest odpowiedzialny za abuf_destroy() po zakończeniu.
 */
abuf_err_t abuf_create(const abuf_cfg_t *cfg, abuf_t *out);

/**
 * @brief Reinicjalizacja bufora, zmiana parametrów.
 *
 * @param[in] b Uchwyt. Nie może być NULL.
 * @param[in] cfg Nowa konfiguracja. Nie może być NULL.
 *                Analogicznie jak w create:
 *                 - cfg->frame_size musi być > 0
 *                 - cfg->capacity_bytes musi być >= 2 * frame_size
 *
 * @return
 *        - ABUF_OK              - nowe parametry ustawione
 *        - ABUF_ERR_INVALID_ARG - złe argumenty
 *        - ABUF_ERR_TOO_SMALL   - nowa pojemność < 2 * frame_size
 *        - ABUF_ERR_NO_MEM      - nowa pojemność (po paddingu) przekracza
 *                                 fizyczny rozmiar zaalokowany w create()
 *        - ABUF_ERR_FAIL        - ktoś czeka w wait_data/wait_space
 *
 * @pre
 *        - Brak otwartego okna acquire (write_acquire bez commit, read_acquire
 *          bez release)
 *        - Brak dostępu współbieżnego z innego taska w trakcie tego wykonania
 *
 * @post
 *        - fill == 0, indeksy write_frame i read_frame wyzerowane
 *        - frame_size i capacity_frames zaktualizowane
 *        - liczniki diagnostyczne wyzerowane
 *        - wskaźnik b->data pozostaje NIEZMIENIONY (zero alokacji)
 */
abuf_err_t abuf_reinit(abuf_t b, const abuf_cfg_t *cfg);

/**
 * @brief Niszczy bufor, zwalnia pamięć.
 *
 * @param[in] b Uchwyt. Nie może być NULL.
 *
 * @return
 *      - ABUF_OK              — bufor zniszczony, pamięć zwolniona
 *      - ABUF_ERR_INVALID_ARG — b == NULL
 *      - ABUF_ERR_FAIL        — reader_task lub writer_task jest nie-NULL,
 *                               czyli jakiś task czeka w wait_data/wait_space.
 *                               Zniszczenie teraz zostawiłoby task
 *                               zablokowany na zawsze (use-after-free).
 *
 * @pre
 *      - Brak otwartego okna acquire (write_acquire bez commit,
 *        read_acquire bez release). Wołający musi zadbać, by wszystkie
 *        okna zostały zwrócone.
 *      - Brak dostępu współbieżnego z innego taska w trakcie tego
 *        wywołania.
 *
 * @post
 *      - Po ABUF_OK: b staje się nieważne — wołający NIE MOŻE użyć
 *        uchwytu po powrocie. Cała pamięć (struct abuf_s + tablica
 *        danych w RAM/PSRAM) zwolniona.
 *      - Po ABUF_ERR_FAIL: bufor pozostaje ważny i zaalokowany; żadna
 *        pamięć nie została zwolniona; wołający może ponowić próbę po
 *        odblokowaniu czekającego taska.
 *      - Po ABUF_ERR_INVALID_ARG: bufor nietknięty.
 *
 * @note Naruszenie @pre (otwarte okno, współbieżny dostęp) to
 *       niezdefiniowane zachowanie — nie sprawdzamy tego w runtime,
 *       bo wymagałoby locka, którego świadomie unikamy.
 */
abuf_err_t abuf_destroy(abuf_t b);

/**
 * @brief Rezerwuje ciągłe okno zapisu w buforze (producent, SPSC).
 *
 * @param[in]  b         Uchwyt. Nie może być NULL.
 * @param[out] ptr       Wskaźnik na wskaźnik. Po sukcesie *ptr wskazuje
 *                       wnętrze bufora. NIE kopiuj tego wskaźnika poza
 *                       czas życia acquire..commit — konsument może
 *                       nadpisać dane po commit. Może być NULL — wtedy
 *                       tylko sprawdzamy dostępność (acquired ustawione).
 * @param[in]  max_bytes Górny limit okna. Zaokrąglany W DÓŁ do
 *                       wielokrotności frame_size. Jeśli 0, funkcja
 *                       zwraca acquired = 0.
 * @param[out] acquired  Rzeczywisty rozmiar okna w bajtach. Nie może
 *                       być NULL.
 *
 * @return
 *      - ABUF_OK              — acquired >= 0; jeśli 0, brak miejsca
 *                               (NIE jest to błąd)
 *      - ABUF_ERR_INVALID_ARG — b == NULL, acquired == NULL
 *
 * @pre
 *      - Tylko JEDEN producent woła tę funkcję dla danego bufora.
 *
 * @post
 *      - acquired jest zawsze wielokrotnością frame_size
 *      - acquired == 0 LUB acquired >= frame_size (żadnych połówek)
 *      - acquired <= min(zaokrąglone_w_dół(max_bytes),
 *                        ciągłe_miejsce_od_write_frame)
 *      - Nie zmienia write_frame ani read_frame
 *      - Jeśli acquired > 0, to *ptr + acquired nie przekracza końca
 *        fizycznej tablicy (okno jest ciągłe — wołający musi zawołać
 *        acquire ponownie po commit, żeby dostać drugi fragment)
 *
 * @note "acquired == 0" znaczy "bufor pełny lub max_bytes < frame_size",
 *       NIE "błąd". Pipeline reaguje przez abuf_wait_space().
 *
 * @note Między acquire a commit ZABRONIONE jest wołanie czegokolwiek,
 *       co zmienia stan bufora. Bufor pozostaje spójny, bo write_frame
 *       się nie zmienił — okno jest niewidoczne dla konsumenta aż do
 *       commit.
 */
abuf_err_t abuf_write_acquire(abuf_t b, void **ptr, size_t max_bytes,
                              size_t *acquired);

/**
 * @brief Publikuje bytes bajtów zapisanych w oknie z abuf_write_acquire.
 *
 * @param[in] b     Uchwyt. Nie może być NULL.
 * @param[in] bytes Liczba bajtów faktycznie wypełnionych w oknie.
 *                  MUSI być wielokrotnością frame_size
 *                  (patrz ABUF_STRICT_FRAME).
 *
 * @return
 *      - ABUF_OK              — write_frame przesunięte, konsument
 *                               widzi dane
 *      - ABUF_ERR_INVALID_ARG — b == NULL, bytes % frame_size != 0,
 *                               bytes > acquired z ostatniego acquire
 *
 * @pre
 *      - Poprzedzone udanym abuf_write_acquire() z acquired >= bytes.
 *      - Tylko producent (task, który wywołał acquire) woła tę funkcję.
 *
 * @post
 *      - write_frame przesunięte o bytes / frame_size (mod capacity_frames)
 *      - Jeśli konsument czeka w wait_data, jest budzony przez
 *        xTaskNotifyGive
 *      - fr_written += bytes / frame_size
 *      - fr_hwm = max(fr_hwm, fill_po_przesunięciu)
 *      - Przy ABUF_ERR_INVALID_ARG stan bufora NIE zmienia się
 *
 * @note Wywołanie z bytes == 0 jest dozwolone — to "anulowanie
 *       rezerwacji". Nic nie publikuje, nic nie psuje.
 *
 * @note Sprawdzenie "bytes > acquired" jest egzekwowane TYLKO w buildach
 *       debug (ABUF_STRICT_FRAME=1) przez assert(). W release bufor nie
 *       pamięta rozmiaru ostatniego acquire — naruszenie to UB.
 */
abuf_err_t abuf_write_commit(abuf_t b, size_t bytes);

/**
 * @brief Pomija nieużywaną końcówkę tablicy i zawija write_frame na indeks 0
 *        (mechanizm Bip-Buffer dla 100% zero-copy).
 *
 * @details
 * Gdy ciągłe miejsce od write_frame do fizycznego końca tablicy jest mniejsze
 * niż wymagany rozmiar pojedynczej ramki (np. ramki PCM dekodera), producent
 * może zamknąć bieżące okrążenie w miejscu write_frame i przeskoczyć na
 * początek tablicy (indeks 0), gdzie dostępne jest większe ciągłe okno.
 * Konsument odczyta dane do punktu zawinięcia, po czym automatycznie wróci
 * na indeks 0.
 *
 * @param[in] b Uchwyt. Nie może być NULL.
 *
 * @return
 *      - ABUF_OK              — write_frame przestawione na 0; kolejne
 *                               abuf_write_acquire() zwróci ciągłe okno od
 *                               początku tablicy
 *      - ABUF_ERR_INVALID_ARG — b == NULL
 *      - ABUF_ERR_FAIL        — zawinięcie niemożliwe w obecnym stanie
 *                               (write_frame < read_frame lub read_frame == 0,
 *                               czyli początek tablicy nie jest jeszcze wolny;
 *                               producent powinien użyć abuf_wait_space())
 *
 * @pre
 *      - Tylko JEDEN producent woła tę funkcję dla danego bufora.
 *      - Brak otwartego okna write_acquire (po abuf_write_acquire należy
 *        najpierw wywołać abuf_write_commit(b, 0)).
 *
 * @post
 *      - Po ABUF_OK: write_frame == 0, a pominięte ramki na końcu tablicy
 *        nie są wliczane do fill ani space aż do momentu, gdy konsument
 *        osiągnie punkt zawinięcia.
 *      - Po ABUF_ERR_FAIL / ABUF_ERR_INVALID_ARG: stan bufora bez zmian.
 */
abuf_err_t abuf_write_wrap(abuf_t b);

/**
 * @brief Rezerwuje ciągłe okno odczytu w buforze (konsument, SPSC).
 *
 * @param[in]  b         Uchwyt. Nie może być NULL.
 * @param[out] ptr       Wskaźnik na wskaźnik. Po sukcesie *ptr wskazuje
 *                       wnętrze bufora. NIE kopiuj poza czas życia
 *                       acquire..release. Może być NULL — wtedy tylko
 *                       sprawdzamy dostępność.
 * @param[in]  max_bytes Górny limit okna. Zaokrąglany W DÓŁ do
 *                       wielokrotności frame_size. Jeśli 0, funkcja
 *                       zwraca acquired = 0.
 * @param[out] acquired  Rzeczywisty rozmiar okna w bajtach. Nie może
 *                       być NULL.
 *
 * @return
 *      - ABUF_OK              — acquired >= 0; jeśli 0, brak danych
 *                               (NIE jest to błąd)
 *      - ABUF_ERR_INVALID_ARG — b == NULL, acquired == NULL
 *
 * @pre
 *      - Tylko JEDEN konsument woła tę funkcję dla danego bufora.
 *
 * @post
 *      - acquired jest zawsze wielokrotnością frame_size
 *      - acquired == 0 LUB acquired >= frame_size
 *      - acquired <= min(zaokrąglone_w_dół(max_bytes),
 *                        ciągłe_dane_od_read_frame)
 *      - Nie zmienia write_frame ani read_frame
 *      - Jeśli acquired > 0, to *ptr + acquired nie przekracza końca
 *        fizycznej tablicy (okno ciągłe — wołający musi zawołać acquire
 *        ponownie po release, żeby dostać drugi fragment)
 *
 * @note "acquired == 0" znaczy "bufor pusty lub fill < frame_size",
 *       NIE "błąd". Pipeline reaguje przez abuf_wait_data().
 *
 * @note Między acquire a release ZABRONIONE jest wołanie czegokolwiek,
 *       co zmienia stan bufora. Bufor pozostaje spójny, bo read_frame
 *       się nie zmienił — producent nie widzi zwolnionego miejsca aż
 *       do release.
 */
abuf_err_t abuf_read_acquire(abuf_t b, void **ptr, size_t max_bytes,
                             size_t *acquired);

/**
 * @brief Publikuje bytes bajtów jako wolne miejsce (przesuwa read_frame).
 *
 * @param[in] b     Uchwyt. Nie może być NULL.
 * @param[in] bytes Liczba bajtów faktycznie zużytych z okna.
 *                  MUSI być wielokrotnością frame_size
 *                  (patrz ABUF_STRICT_FRAME).
 *
 * @return
 *      - ABUF_OK              — read_frame przesunięte, producent widzi
 *                               wolne miejsce
 *      - ABUF_ERR_INVALID_ARG — b == NULL, bytes % frame_size != 0,
 *                               bytes > acquired z ostatniego acquire
 *
 * @pre
 *      - Poprzedzone udanym abuf_read_acquire() z acquired >= bytes.
 *      - Tylko konsument (task, który wywołał acquire) woła tę funkcję.
 *
 * @post
 *      - read_frame przesunięte o bytes / frame_size (mod capacity_frames)
 *      - Jeśli producent czeka w wait_space, jest budzony przez
 *        xTaskNotifyGive
 *      - fr_read += bytes / frame_size
 *      - Przy ABUF_ERR_INVALID_ARG stan bufora NIE zmienia się
 *
 * @note Wywołanie z bytes == 0 jest dozwolone — to "anulowanie
 *       rezerwacji". Nic nie publikuje, nic nie psuje.
 *
 * @note Sprawdzenie "bytes > acquired" jest egzekwowane TYLKO w buildach
 *       debug (ABUF_STRICT_FRAME=1) przez assert().
 */
abuf_err_t abuf_read_release(abuf_t b, size_t bytes);

/* ====================================================================
 * INTROSPEKCJA
 * ==================================================================== */

/**
 * @brief Zwraca aktualne wypełnienie bufora w bajtach.
 *
 * @param[in]  b    Uchwyt. Nie może być NULL.
 * @param[out] fill Wypełnienie w bajtach. Zawsze wielokrotność
 *                  frame_size. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG (b == NULL, fill == NULL).
 *
 * @note To migawka. Inny task może zmienić wypełnienie natychmiast po
 *       powrocie z tej funkcji. Wartość jest poprawna tylko w momencie
 *       odczytu (i tylko dla wołającego, który jest producentem lub
 *       konsumentem — dla postronnego obserwatora może być chwilowo
 *       niespójna).
 */
abuf_err_t abuf_fill(abuf_t b, size_t *fill);

/**
 * @brief Zwraca aktualne wolne miejsce w bajtach.
 *
 * @param[in]  b     Uchwyt. Nie może być NULL.
 * @param[out] space Wolne miejsce w bajtach. Zawsze wielokrotność
 *                   frame_size. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG.
 *
 * @note space = capacity - frame_size - fill (jedna ramka zawsze pusta).
 * @note Migawka — patrz abuf_fill.
 */
abuf_err_t abuf_space(abuf_t b, size_t *space);

/**
 * @brief Zwraca fizyczną pojemność bufora w bajtach.
 *
 * @param[in]  b   Uchwyt. Nie może być NULL.
 * @param[out] cap Pojemność w bajtach (wielokrotność frame_size).
 *                 Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG.
 *
 * @note To pojemność FIZYCZNA, łącznie z tą jedną zawsze pustą ramką.
 *       Maksymalne osiągalne fill to cap - frame_size.
 * @note Wartość stała przez całe życie bufora.
 */
abuf_err_t abuf_capacity(abuf_t b, size_t *cap);

/**
 * @brief Zwraca rozmiar ramki w bajtach.
 *
 * @param[in]  b   Uchwyt. Nie może być NULL.
 * @param[out] out Rozmiar ramki w bajtach. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG.
 *
 * @note Wartość stała przez całe życie bufora (nie ma settera).
 */
abuf_err_t abuf_frame_size(abuf_t b, uint32_t *out);

/* ====================================================================
 * OCZEKIWANIE BLOKUJĄCE (tylko z FreeRTOS)
 * ==================================================================== */

#ifdef ABUF_USE_FREERTOS

/**
 * @brief Czeka, aż w buforze pojawią się dane (fill > 0).
 *
 * @param[in] b          Uchwyt. Nie może być NULL.
 * @param[in] timeout_ms Maksymalny czas oczekiwania w ms. 0 oznacza
 *                       "sprawdź i wróć natychmiast" (bez blokowania).
 *
 * @return
 *      - true  — fill > 0 w momencie powrotu
 *      - false — upłynął timeout, a fill wciąż 0 (lub b == NULL)
 *
 * @pre
 *      - Tylko JEDEN task konsumenta woła tę funkcję dla danego bufora.
 *      - Task wołający nie używa xTaskNotifyGive/Wait do innych celów
 *        w trakcie oczekiwania (mechanizm notyfikacji jest współdzielony).
 *
 * @post
 *      - Task bieżący jest zarejestrowany jako reader_task tylko na czas
 *        trwania wywołania; po powrocie rejestracja jest usunięta.
 *      - Stan bufora (write_frame, read_frame) nie zmienia się.
 *
 * @note W normalnej pracy SPSC nie ma spuriornych wybudzeń — budzi nas
 *       tylko producent w abuf_write_commit. Jeśli aplikacja używa
 *       notyfikacji taska do innych celów, może wystąpić spuriorne
 *       wybudzenie; wołający powinien być przygotowany na ponowne
 *       sprawdzenie warunku.
 * @note Kolejne wywołanie wait_data po powrocie true może od razu
 *       zwrócić true (dane wciąż są) lub false (konsument je zużył).
 */
bool abuf_wait_data(abuf_t b, uint32_t timeout_ms);

/**
 * @brief Czeka, aż w buforze pojawi się wolne miejsce (space > 0).
 *
 * @param[in] b          Uchwyt. Nie może być NULL.
 * @param[in] timeout_ms Maksymalny czas oczekiwania w ms. 0 = sprawdź
 *                       i wróć natychmiast.
 *
 * @return
 *      - true  — space > 0 w momencie powrotu
 *      - false — upłynął timeout, a space wciąż 0 (lub b == NULL)
 *
 * @pre
 *      - Tylko JEDEN task producenta woła tę funkcję dla danego bufora.
 *      - Task wołający nie używa notyfikacji do innych celów.
 *
 * @post
 *      - Task bieżący jest zarejestrowany jako writer_task tylko na czas
 *        trwania wywołania; po powrocie rejestracja usunięta.
 *      - Stan bufora nie zmienia się.
 *
 * @note Symetryczne do abuf_wait_data.
 */
bool abuf_wait_space(abuf_t b, uint32_t timeout_ms);

#endif /* ABUF_USE_FREERTOS */

/* ====================================================================
 * WARIANTY KOPIUJĄCE (memcpy, nie zero-copy)
 * ==================================================================== */

#ifdef ABUF_MEMCPY_VARIANT

/**
 * @brief Kopiuje dane do bufora (acquire + memcpy + commit w pętli).
 *
 * @param[in]  b       Uchwyt. Nie może być NULL.
 * @param[in]  src     Dane źródłowe. Nie może być NULL.
 * @param[in]  bytes   Liczba bajtów do zapisania. MUSI być
 *                     wielokrotnością frame_size.
 * @param[out] written Rzeczywista liczba zapisanych bajtów. Może być
 *                     mniejsza niż bytes, jeśli bufor się zapełnił.
 *                     Nie może być NULL.
 *
 * @return
 *      - ABUF_OK              — *written ustawione; może być < bytes
 *      - ABUF_ERR_INVALID_ARG — b == NULL, src == NULL, written == NULL,
 *                               bytes % frame_size != 0
 *
 * @pre
 *      - Tylko JEDEN producent woła tę funkcję.
 *
 * @post
 *      - *written <= bytes, *written % frame_size == 0
 *      - Jeśli *written < bytes, bufor jest pełny (space == 0 po powrocie)
 *      - fr_written zwiększone o *written / frame_size
 *      - fr_hwm zaktualizowane
 *      - fr_overrun zwiększone o (bytes - *written) / frame_size,
 *        jeśli *written < bytes
 *
 * @note To NIE jest atomowe w sensie "wszystko albo nic" — jeśli bufor
 *       się zapełni w trakcie, kopiuje tyle, ile się zmieściło, i
 *       zwraca częściowy wynik. Wywołujący musi sprawdzić *written.
 * @note Dla zero-copy użyj bezpośrednio abuf_write_acquire + commit.
 */
abuf_err_t abuf_write(abuf_t b, const void *src, size_t bytes, size_t *written);

/**
 * @brief Kopiuje dane z bufora (acquire + memcpy + release w pętli).
 *
 * @param[in]  b    Uchwyt. Nie może być NULL.
 * @param[out] dst  Bufor docelowy. Nie może być NULL.
 * @param[in]  bytes Liczba bajtów do odczytania. MUSI być
 *                   wielokrotnością frame_size.
 * @param[out] read  Rzeczywista liczba odczytanych bajtów. Może być
 *                   mniejsza niż bytes, jeśli bufor był pusty.
 *                   Nie może być NULL.
 *
 * @return
 *      - ABUF_OK              — *read ustawione; może być < bytes
 *      - ABUF_ERR_INVALID_ARG — b == NULL, dst == NULL, read == NULL,
 *                               bytes % frame_size != 0
 *
 * @pre
 *      - Tylko JEDEN konsument woła tę funkcję.
 *
 * @post
 *      - *read <= bytes, *read % frame_size == 0
 *      - Jeśli *read < bytes, bufor jest pusty (fill == 0 po powrocie)
 *      - fr_read zwiększone o *read / frame_size
 *      - fr_underrun zwiększone o (bytes - *read) / frame_size,
 *        jeśli *read < bytes
 *
 * @note Symetryczne do abuf_write.
 */
abuf_err_t abuf_read(abuf_t b, void *dst, size_t bytes, size_t *read);

#endif /* ABUF_MEMCPY_VARIANT */

/* ====================================================================
 * POZOSTAŁE
 * ==================================================================== */

/**
 * @brief Odrzuca wszystkie dane w buforze (fill = 0).
 *
 * @param[in] b Uchwyt. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG (b == NULL).
 *
 * @pre
 *      - OBA taski (producent i konsument) są ZATRZYMANE. Wywołanie w
 *        trakcie ich pracy to wyścig z aktualizacją write_frame i/lub
 *        read_frame — niezdefiniowane zachowanie.
 *        Typowe użycie: zmiana źródła w pipeline, gdy zadania są
 *        wstrzymane.
 *
 * @post
 *      - read_frame = write_frame (fill = 0)
 *      - write_frame bez zmian (kolejny zapis idzie od tej samej pozycji)
 *      - fr_written, fr_read, fr_hwm, fr_overrun, fr_underrun BEZ zmian
 *        (to liczniki całego życia bufora — do zerowania służy
 *        abuf_reset_diag)
 *
 * @note Nie budzi żadnych czekających tasków. Jeśli ktoś czeka w
 *       wait_data, będzie czekał dalej (co jest poprawne — po flush
 *       bufor jest pusty).
 */
abuf_err_t abuf_flush(abuf_t b);

/**
 * @brief Zwraca migawkę diagnostyki bufora.
 *
 * @param[in]  b   Uchwyt. Nie może być NULL.
 * @param[out] out Struktura do wypełnienia. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG.
 *
 * @post
 *      - *out wypełnione aktualnymi wartościami
 *      - fr_fill to migawka fill w momencie odczytu
 *      - fr_capacity = fizyczna pojemność w ramkach
 *      - fr_size = frame_size w bajtach
 *      - fr_written / fr_read to liczniki całego życia bufora
 *
 * @note To migawka — pola są czytane w różnych momentach i mogą być
 *       wewnętrznie niespójne (np. fr_written z jednej chwili, fr_fill
 *       z innej). Dla diagnostyki to akceptowalne.
 * @note fr_written i fr_read są 64-bitowe — odczyt na Xtensa nie jest
 *       atomowy, może wystąpić rozdarcie. Dla diagnostyki OK.
 */
abuf_err_t abuf_get_diag(abuf_t b, abuf_diag_t *out);

/**
 * @brief Zeruje liczniki diagnostyczne.
 *
 * @param[in] b Uchwyt. Nie może być NULL.
 *
 * @return ABUF_OK lub ABUF_ERR_INVALID_ARG.
 *
 * @pre
 *      - Zalecane przy zatrzymanych taskach, ale nie wymagane —
 *        najgorszym skutkiem wyścigu jest utrata pojedynczej
 *        aktualizacji licznika.
 *
 * @post
 *      - fr_written = fr_read = 0
 *      - fr_hwm = 0
 *      - fr_overrun = fr_underrun = 0
 *      - fr_fill, fr_capacity, fr_size BEZ zmian (to nie są liczniki)
 *      - Stan bufora (write_frame, read_frame) BEZ zmian
 */
abuf_err_t abuf_reset_diag(abuf_t b);

/**
 * @brief Zamienia kod błędu na czytelny string.
 *
 * @param[in] err Kod błędu.
 *
 * @return Statyczny string, nigdy NULL. Dla nieznanych kodów zwraca
 *         "UNKNOWN".
 *
 * @note Wskazany string jest statyczny — nie zwalniaj go. Funkcja jest
 *       bezpieczna wątkowo (żadnej alokacji, żadnego stanu).
 */
const char *abuf_err_to_str(abuf_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* ABUF_H */