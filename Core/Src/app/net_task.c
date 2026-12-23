#include "app/net_task.h"
#include "app/config.h"
#include "app/format.h"
#include "app/history_data.h"
#include "app/logo_cache.h"
#include "app/net_link.h"
#include "app/settings.h"
#include "app/stock_api.h"
#include "app/stock_data.h"
#include "app/watchdog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* After a failed refresh try again this soon instead of a full interval. */
#define RETRY_DELAY_MS 30000U

/* Boil a fetch error down to what fits the status bar. */
static void report_problem(const char *error)
{
  char text[STOCK_PROBLEM_LENGTH];
  const char *status = strstr(error, "HTTP/1.");
  if (status != NULL && strlen(status) > 9U)
  {
    int code = atoi(status + 9);
    if (code == 401 || code == 403) snprintf(text, sizeof(text), "token refused");
    else snprintf(text, sizeof(text), "HTTP %d", code % 1000);
  }
  else if (strstr(error, "X509") != NULL || strstr(error, "CA bundle") != NULL)
  {
    snprintf(text, sizeof(text), "cert error");
  }
  else if (strstr(error, "no network") != NULL)
  {
    snprintf(text, sizeof(text), "offline");
  }
  else if (strstr(error, "TCP connect") != NULL || strstr(error, "TLS") != NULL ||
           strstr(error, "timeout") != NULL)
  {
    snprintf(text, sizeof(text), "no server");
  }
  else
  {
    snprintf(text, sizeof(text), "no data");
  }
  stock_data_set_problem(text);
}

static void wait_for_refresh_or_settings(uint32_t delay_ms,
                                         uint32_t settings_seen)
{
  uint32_t start = osKernelSysTick();
  while ((osKernelSysTick() - start) < delay_ms &&
         settings_generation() == settings_seen &&
         !history_data_request_pending())
  {
    watchdog_checkin(WATCHDOG_NET);
    osDelay(250);
  }
}

static void net_wait_for_ip(void)
{
  printf("[net] waiting for a link (ethernet or wifi)...\r\n");
  net_link_kind_t kind = NET_LINK_NONE;
  while (kind == NET_LINK_NONE)
  {
    watchdog_checkin(WATCHDOG_NET);   /* no cable is not a hang */
    /* Ethernet normally wins the race; WiFi association takes ~10 s, so
     * this usually returns as soon as DHCP binds on the wire. */
    kind = net_link_wait_ready(30000U);
    if (kind == NET_LINK_NONE) printf("[net] still no link...\r\n");
  }

  net_link_status_t status;
  net_link_get_status(&status);
  printf("[net] %s up. IP  = %s\r\n", net_link_name(kind), status.ip);
  printf("[net]          GW  = %s\r\n", status.gateway);
  printf("[net]          MASK= %s\r\n", status.netmask);
}

void StartNetTask(void const *argument)
{
  (void)argument;
  char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH];
  size_t symbol_count = settings_get_symbols(symbols);
  uint32_t settings_seen = settings_generation();

  net_wait_for_ip();
  stock_api_init();

  for (;;)
  {
    watchdog_checkin(WATCHDOG_NET);
    history_request_t history_request;
    if (history_data_take_request(&history_request))
    {
      history_snapshot_t history = { 0 };
      char error[96];
      printf("[history] fetching %s %s...\r\n", history_request.symbol,
             history_request.range);
      if (stock_api_fetch_history(&history_request, &history, error,
                                  sizeof(error)) == 0)
      {
        if (history_data_request_current(history_request.generation))
        {
          history_data_publish(&history);
          printf("[history] %s %s: %u points\r\n", history.symbol,
                 history.range, (unsigned)history.point_count);
        }
      }
      else
      {
        history_data_publish_error(&history_request, error);
        printf("[history] %s %s failed: %s\r\n", history_request.symbol,
               history_request.range, error);
      }
      continue;
    }

    if (settings_generation() != settings_seen)
    {
      symbol_count = settings_get_symbols(symbols);
      settings_seen = settings_generation();
      /* Shares, alerts and the interval also bump the generation; only drop
       * what is gone so the other rows keep their prices meanwhile. */
      stock_data_keep(symbols, symbol_count);
      printf("[stock] settings updated\r\n");
    }

    /* One batch request refreshes the whole watchlist (the API's
     * /stocks endpoint); the keep-alive connection makes it a single
     * round-trip. */
    static stock_snapshot_t snapshots[APP_MAX_SYMBOLS];   /* 3 KB: off the stack */
    bool refreshed = false;
    size_t fetched = 0;
    char error[96];
    printf("[stock] fetching %u symbols...\r\n", (unsigned)symbol_count);
    if (stock_api_fetch_quotes(symbols, symbol_count, snapshots, &fetched,
                               error, sizeof(error)) == 0)
    {
      refreshed = true;
      stock_data_set_problem("");
      for (size_t i = 0; i < fetched; ++i)
      {
        char price[20];
        char change[20];
        format_decimal_2(price, sizeof(price), snapshots[i].last, 0);
        format_decimal_2(change, sizeof(change), snapshots[i].change_pct, 1);
        printf("[stock] %s %s (%s%%), %u spark points\r\n",
               snapshots[i].symbol, price, change,
               (unsigned)snapshots[i].close_count);
        stock_data_publish(&snapshots[i]);
      }
      /* Symbols the API omitted (unknown/failed) get an error status so
       * the UI shows why they never turn fresh. */
      for (size_t i = 0; i < symbol_count; ++i)
      {
        bool found = false;
        for (size_t j = 0; j < fetched; ++j)
        {
          if (strcmp(symbols[i], snapshots[j].symbol) == 0) found = true;
        }
        /* Keep an earlier price if there is one: the API skipped it once. */
        static stock_snapshot_t previous;
        if (!found && !(stock_data_get_symbol(symbols[i], &previous) &&
                        previous.fresh))
        {
          stock_snapshot_t missing = { 0 };
          snprintf(missing.symbol, sizeof(missing.symbol), "%.11s",
                   symbols[i]);
          snprintf(missing.status, sizeof(missing.status), "no quote");
          printf("[stock] %s missing from batch response\r\n", symbols[i]);
          stock_data_publish(&missing);
        }
      }
    }
    else
    {
      printf("[stock] batch fetch failed: %s\r\n", error);
      report_problem(error);
    }

    /* Fetch pending logos (PNG -> SDRAM cache; ui_task displays them).
     * AMD is skipped: the UI always uses the bundled green asset. A
     * pending history request preempts the remaining logos - they will
     * be retried next cycle. */
    /* Not after a failed batch: the logos would fail the same way and use up
     * their few attempts. */
    for (size_t i = 0; refreshed && i < symbol_count; ++i)
    {
      const char *symbol = symbols[i];
      watchdog_checkin(WATCHDOG_NET);
      if (history_data_request_pending()) break;
      if (strcmp(symbol, "AMD") == 0 || !logo_cache_should_fetch(symbol))
      {
        continue;
      }
      const uint8_t *png = NULL;
      size_t png_len = 0;
      char logo_error[64];
      if (stock_api_fetch_logo(symbol, &png, &png_len, logo_error,
                               sizeof(logo_error)) == 0)
      {
        logo_cache_store(symbol, png, png_len);
        printf("[logo] %s cached (%u bytes)\r\n", symbol, (unsigned)png_len);
      }
      else
      {
        logo_cache_mark_failed(symbol);
        printf("[logo] %s logo failed: %s\r\n", symbol, logo_error);
      }
    }

    uint32_t delay_ms = settings_get_refresh_seconds() * 1000U;
    if (!refreshed && delay_ms > RETRY_DELAY_MS) delay_ms = RETRY_DELAY_MS;
    wait_for_refresh_or_settings(delay_ms, settings_seen);
  }
}
