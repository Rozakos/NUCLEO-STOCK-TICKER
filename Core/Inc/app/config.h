/**
 * config.h  —  non-secret application configuration for the STM32 stock ticker.
 *
 * Port of Rozakos/CYD-Stock-Ticker to the STM32F746G-DISCO.
 * Secret values (API token, host) live in secrets.h (git-ignored).
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include "app/secrets.h"

/* Firmware version reported to the Rozakos Home app (GET /api/device-info). */
#define APP_FW_VERSION        "1.2.0"

/* ---- Display (onboard RK043FN48H-CT672B panel) ------------------------- */
#define LCD_WIDTH             480
#define LCD_HEIGHT            272
/* LTDC layer-0 framebuffer base (external SDRAM via FMC). */
#define LCD_FB_BASE_ADDR      0xC0000000U

/* ---- Symbols to track (compile-time for now; runtime/web admin later) -- */
#define STOCK_SYMBOLS         { "AMD", "NVDA", "AAPL", "MSFT", "TSLA" }
#define STOCK_SYMBOL_COUNT    5

/* Default history range for the trend screen: 1D 1W 1M 6M 1Y 5Y Max */
#define STOCK_DEFAULT_RANGE   "1D"

/* ---- Time display -------------------------------------------------------
 * No timezone database: chart axis times are epoch + the standard (winter)
 * offset, minutes east of UTC, plus an hour while EU summer time is on.
 * 120 = EET (Athens). Set APP_EU_SUMMER_TIME to 0 outside the EU. */
#define APP_UTC_OFFSET_MINUTES 120
#define APP_EU_SUMMER_TIME     1

/* ---- Refresh cadence ---------------------------------------------------- */
#define STOCK_REFRESH_MS      (60U * 1000U)   /* poll each symbol every 60 s */

/* ---- Networking --------------------------------------------------------- */
/* Use DHCP (1) or the static config below (0). */
#define NET_USE_DHCP          1
/* Static fallback (only used when NET_USE_DHCP == 0). */
#define NET_STATIC_IP         "192.168.1.50"
#define NET_STATIC_NETMASK    "255.255.255.0"
#define NET_STATIC_GW         "192.168.1.1"

/* ---- TLS ---------------------------------------------------------------- */
/* 1 = skip server-cert verification (INSECURE, bring-up only).
 * 0 = verify against the root CAs in app/tls_ca_cert_data.h (preferred). */
#define TLS_INSECURE_SKIP_VERIFY  0

/* ---- Console ------------------------------------------------------------ */
/* printf() is retargeted to USART1 (ST-Link VCP) at 115200 8N1. */

/* ---- HC-05 Bluetooth (UART7 on Arduino A4/A5) ---------------------------
 * 9600 is the HC-05's factory data-mode baud, so this works with a module
 * straight out of the bag. To go faster, put the module in AT mode (hold KEY
 * high while powering up) and issue AT+UART=115200,0,0 - then change this to
 * match. See AGENTS.md §9. */
#define HC05_BAUD                 9600U

/* Mirror the printf debug console over Bluetooth at boot. Toggle at runtime
 * with the console's "log off" / "log on" commands - the mirror interleaves
 * with command replies, which is useful while watching a bring-up and noisy
 * while typing. */
#define HC05_LOG_MIRROR_DEFAULT   1

/* How often the console re-evaluates price alerts. */
#define ALERT_POLL_MS             2000U

#endif /* APP_CONFIG_H */
