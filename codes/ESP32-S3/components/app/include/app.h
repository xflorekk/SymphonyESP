/**
 * @file app.h
 */
#ifndef APP_H
#define APP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "app_cmd.h"

typedef enum {
  APP_OK = 0,
  APP_ERR_INVALID_ARG = -1,
} app_err_t;

typedef struct app_s *app_t;

typedef struct {

} app_cfg_t;

/* API */

app_err_t app_init();

app_err_t app_start();

app_err_t app_destroy();

#ifdef __cplusplus
}
#endif

#endif /* APP_H */