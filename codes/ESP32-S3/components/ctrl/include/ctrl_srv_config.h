#ifndef CTRL_SRV_CONFIG_H
#define CTRL_SRV_CONFIG_H

#define CTRL_SRV_DEFAULT_PORT 9001
#define CTRL_SRV_MAX_CLIENTS 4
#define CTRL_SRV_RX_BUF_SIZE 512 /* Bufor na jedną linię JSON */
#define CTRL_SRV_TASK_STACK 8192 /* Stos taska serwera */
#define CTRL_SRV_TASK_PRIO 4
#define CTRL_SRV_TASK_CORE 0

/* Rozmiar pamięci na całą strukturę (stos + bufory + zmienne) */
#define CTRL_SRV_STORAGE_SIZE 16384

#endif /* CTRL_SRV_CONFIG_H */