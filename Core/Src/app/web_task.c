#include "app/web_task.h"
#include "app/config.h"
#include "app/format.h"
#include "app/net_link.h"
#include "app/settings.h"
#include "app/stock_data.h"
#include "app/watchdog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cmsis_os.h"
#include "mbedtls/base64.h"
#include "stm32f7xx_hal.h"

/* Optional admin password (secrets.h). Empty = open admin page, as before.
 * When set, every request needs HTTP Basic auth as user "admin". It is only
 * a LAN speed bump (plain HTTP), but it stops anyone else on the network --
 * or a web page you visit -- from changing the watchlist or API token. */
#ifndef ADMIN_PASSWORD
#define ADMIN_PASSWORD ""
#endif

#define WEB_BUFFER_ADDR ((char *)0xC0068000U)
#define WEB_BUFFER_SIZE (20U * 1024U)

/* How long a connected browser may dawdle mid-request before we give up. */
#define WEB_CLIENT_TIMEOUT_MS 5000U
/* Browsers open spare connections and send nothing on them. We serve one
 * client at a time, so do not let those hold up the real request. */
#define WEB_FIRST_BYTE_TIMEOUT_MS 1500U

static size_t append(char *buffer, size_t used, const char *text)
{
  size_t length = strlen(text);
  if (used + length < WEB_BUFFER_SIZE)
  {
    memcpy(buffer + used, text, length);
    return used + length;
  }
  return used;
}

static size_t append_symbols_page(char *buffer)
{
  char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH];
  stock_snapshot_t stocks[APP_MAX_SYMBOLS];
  float shares[APP_MAX_SYMBOLS];
  size_t symbol_count = settings_get_symbols(symbols);
  size_t stock_count = stock_data_get_all(stocks);
  settings_get_shares(shares);
  size_t used = 0;

  used = append(buffer, used,
    "<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Rozakos Industries - Stock Ticker</title><style>"
    ":root{--bg:#0d1117;--card:#161b22;--border:#30363d;--text:#e6edf3;--muted:#8b949e;--red:#c42525;--green:#4ade80}"
    "*{box-sizing:border-box}body{font-family:system-ui,sans-serif;max-width:540px;margin:auto;padding:0 16px 24px;background:var(--bg);color:var(--text)}"
    "header{background:#110808;border-bottom:1px solid #3d1c1c;margin:0 -16px 18px;padding:16px}h1{font-size:20px;margin:0}h2{font-size:11px;margin:22px 0 8px;color:var(--muted);text-transform:uppercase;letter-spacing:1.5px}"
    ".card,table{width:100%;background:var(--card);border:1px solid var(--border);border-radius:8px}.card{padding:12px;margin:7px 0;display:flex;justify-content:space-between}"
    "table{border-collapse:separate;border-spacing:0;overflow:hidden}td{padding:9px 12px;border-top:1px solid var(--border)}tr:first-child td{border-top:0}"
    ".muted{color:var(--muted)}input,button{padding:9px;border-radius:6px;border:1px solid var(--border);background:#0d1117;color:var(--text);font-size:15px}"
    "button{background:var(--red);font-weight:bold}.add{display:flex;gap:8px}.add input{flex:1;min-width:0}.del{padding:5px 10px}.right{text-align:right}.up{color:var(--green)}.down{color:#f87171}"
    "</style></head><body><header><h1>ROZAKOS INDUSTRIES</h1><div class=muted>STM32 Stock Ticker Web Admin</div></header>"
    "<h2>Live Markets</h2>");

  for (size_t i = 0; i < symbol_count; ++i)
  {
    const stock_snapshot_t *found = NULL;
    for (size_t j = 0; j < stock_count; ++j)
    {
      if (strcmp(symbols[i], stocks[j].symbol) == 0) found = &stocks[j];
    }
    char row[360];
    if (found != NULL && found->fresh)
    {
      char price[20], change[20], holding[64] = "";
      format_decimal_2(price, sizeof(price), found->last, 0);
      format_decimal_2(change, sizeof(change), found->change_pct, 1);
      if (shares[i] > 0.0f)
      {
        char value[20];
        format_decimal_2(value, sizeof(value), shares[i] * found->last, 0);
        snprintf(holding, sizeof(holding),
                 "<span class=muted>$%s</span> &nbsp; ", value);
      }
      snprintf(row, sizeof(row),
               "<div class=card><strong>%s</strong><span>%s$%s &nbsp; <span class=%s>%s%%</span></span></div>",
               symbols[i], holding, price,
               found->change_pct >= 0.0f ? "up" : "down", change);
    }
    else
    {
      snprintf(row, sizeof(row),
               "<div class=card><strong>%s</strong><span class=muted>waiting...</span></div>",
               symbols[i]);
    }
    used = append(buffer, used, row);
  }

  used = append(buffer, used,
                "<h2>Symbols &amp; Shares Owned</h2><table>");
  for (size_t i = 0; i < symbol_count; ++i)
  {
    char row[520];
    char quantity[20];
    format_decimal_2(quantity, sizeof(quantity), shares[i], 0);
    snprintf(row, sizeof(row),
             "<tr><td><strong>%s</strong></td><td>"
             "<form class=add method=POST action=/shares>"
             "<input type=hidden name=i value=%u>"
             "<input name=qty type=number step=any min=0 value=%s style='width:110px;flex:none'>"
             "<button class=del type=submit>Set</button></form></td>"
             "<td class=right>"
             "<form method=POST action=/delete><input type=hidden name=i value=%u>"
             "<button class=del type=submit>&times;</button></form></td></tr>",
             symbols[i], (unsigned)i, quantity, (unsigned)i);
    used = append(buffer, used, row);
  }
  used = append(buffer, used, "</table>");

  /* Price alerts are pushed over Bluetooth (HC-05), so they are only useful
   * with a paired phone - say so rather than leaving a dead-looking form. */
  float alert_above[APP_MAX_SYMBOLS];
  float alert_below[APP_MAX_SYMBOLS];
  settings_get_alerts(alert_above, alert_below);
  used = append(buffer, used, "<h2>Price Alerts</h2><table>");
  for (size_t i = 0; i < symbol_count; ++i)
  {
    char row[620];
    char high[20];
    char low[20];
    format_decimal_2(high, sizeof(high), alert_above[i], 0);
    format_decimal_2(low, sizeof(low), alert_below[i], 0);
    snprintf(row, sizeof(row),
             "<tr><td><strong>%s</strong></td><td>"
             "<form class=add method=POST action=/alerts>"
             "<input type=hidden name=i value=%u>"
             "<input name=above type=number step=any min=0 value=%s "
             "placeholder=above style='width:96px;flex:none'>"
             "<input name=below type=number step=any min=0 value=%s "
             "placeholder=below style='width:96px;flex:none'>"
             "<button class=del type=submit>Set</button></form></td></tr>",
             symbols[i], (unsigned)i, high, low);
    used = append(buffer, used, row);
  }
  used = append(buffer, used,
      "</table><p class=muted>0 disables that side. Alerts are delivered to "
      "a phone paired with the HC-05 over Bluetooth.</p>");

  char form[2300];
  snprintf(form, sizeof(form),
    "<datalist id=symbols><option value=AAPL><option value=MSFT><option value=GOOGL>"
    "<option value=AMZN><option value=META><option value=TSLA><option value=NVDA>"
    "<option value=AMD><option value=INTC><option value=TSM><option value=HPE>"
    "<option value=NOK><option value=SPY><option value=QQQ></datalist>"
    "<h2>Add Symbol</h2><form class=add method=POST action=/add>"
    "<input name=symbol placeholder=AMD maxlength=11 required list=symbols>"
    "<button type=submit>Add</button></form>"
    "<h2>Settings</h2><form class=add method=POST action=/settings>"
    "<input name=refresh_s type=number min=15 max=3600 value=%lu required>"
    "<button type=submit>Save refresh</button></form>"
    "<p class=muted>Seconds between quote refreshes. Up to %u symbols.</p>",
    (unsigned long)settings_get_refresh_seconds(), APP_MAX_SYMBOLS);
  used = append(buffer, used, form);

  /* API token: never echoed back, only whether a custom one is in use. */
  char token[APP_API_TOKEN_LENGTH];
  size_t token_length = settings_get_api_token(token, sizeof(token));
  char token_form[900];
  snprintf(token_form, sizeof(token_form),
    "<h2>API Token</h2><form class=add method=POST action=/token>"
    "<input name=token type=password autocomplete=off placeholder='new bearer token' maxlength=%u>"
    "<button type=submit>Save</button></form>"
    "<p class=muted>%s%s%s Paste a per-device key from the stock-api page; "
    "save an empty field to go back to the firmware's built-in token.</p>",
    (unsigned)(APP_API_TOKEN_LENGTH - 1U),
    token_length > 0U ? "Using a custom token ending in <strong>&hellip;" :
                        "Using the token built into the firmware.",
    token_length > 0U ? token + (token_length > 4U ? token_length - 4U : 0U) : "",
    token_length > 0U ? "</strong>." : "");
  used = append(buffer, used, token_form);
  used = append(buffer, used,
    "<p class=muted>Changes apply immediately and are saved to the SD card "
    "(or internal flash) a couple of seconds later, so they survive a reboot.</p>");
  char reset_line[160];
  snprintf(reset_line, sizeof(reset_line),
           "<p class=muted>Last reset: %s</p></body></html>",
           watchdog_last_reset_text());
  used = append(buffer, used, reset_line);
  buffer[used] = '\0';
  return used;
}

static void url_decode(char *value)
{
  char *out = value;
  for (char *in = value; *in != '\0'; ++in)
  {
    if (*in == '+')
    {
      *out++ = ' ';
    }
    else if (*in == '%' && in[1] != '\0' && in[2] != '\0')
    {
      unsigned hex;
      if (sscanf(in + 1, "%2x", &hex) == 1)
      {
        *out++ = (char)hex;
        in += 2;
      }
    }
    else
    {
      *out++ = *in;
    }
  }
  *out = '\0';
}

static void send_all(net_conn_t *client, const char *data, size_t length)
{
  size_t sent = 0;
  while (sent < length)
  {
    /* net_conn_send splits to the ESP-01's 2 kB AT+CIPSEND limit itself. */
    int result = net_conn_send(client, (const uint8_t *)data + sent,
                               length - sent);
    if (result <= 0) break;
    sent += (size_t)result;
  }
}

static int receive_request(net_conn_t *client, char *request, size_t capacity)
{
  size_t used = 0;
  size_t expected = 0;
  while (used < capacity - 1U)
  {
    int received = net_conn_recv(client, (uint8_t *)request + used,
                                 capacity - 1U - used);
    if (received <= 0) break;
    used += (size_t)received;
    request[used] = '\0';
    client->timeout_ms = WEB_CLIENT_TIMEOUT_MS;

    char *body = strstr(request, "\r\n\r\n");
    if (body != NULL)
    {
      if (expected == 0U)
      {
        expected = (size_t)(body + 4 - request);
        for (char *line = strstr(request, "\r\n"); line != NULL && line < body;
             line = strstr(line + 2, "\r\n"))
        {
          if (strncasecmp(line + 2, "Content-Length:", 15) == 0)
          {
            expected += (size_t)strtoul(line + 17, NULL, 10);
            break;
          }
        }
      }
      if (used >= expected) break;
    }
  }
  request[used] = '\0';
  return (int)used;
}

static char *form_value(char *request, const char *name)
{
  char *body = strstr(request, "\r\n\r\n");
  if (body == NULL) return NULL;
  body += 4;

  size_t name_length = strlen(name);
  for (char *field = body; field != NULL && *field != '\0';)
  {
    if (strncmp(field, name, name_length) == 0 && field[name_length] == '=')
    {
      char *value = field + name_length + 1U;
      char *end = strchr(value, '&');
      if (end != NULL) *end = '\0';
      url_decode(value);
      return value;
    }
    field = strchr(field, '&');
    if (field != NULL) ++field;
  }
  return NULL;
}

/* ---- Rozakos local device protocol --------------------------------------
 * Read-only JSON for the Rozakos Home app (identity + live quotes), the same
 * contract the ESP32 devices serve. Deliberately outside the admin password:
 * it exposes nothing that isn't already on the screen. */
static void send_json(net_conn_t *client, const char *body, size_t length)
{
  char header[160];
  int header_length = snprintf(header, sizeof(header),
      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
      "Content-Length: %u\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n",
      (unsigned)length);
  send_all(client, header, (size_t)header_length);
  send_all(client, body, length);
}

static void device_id(char *out, size_t size)
{
  uint32_t uid = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2();
  snprintf(out, size, "nucleo-ticker-%04lx", (unsigned long)((uid ^ (uid >> 16)) & 0xFFFFU));
}

static void send_api_info(net_conn_t *client)
{
  char id[24];
  device_id(id, sizeof(id));
  char *body = WEB_BUFFER_ADDR;
  int length = snprintf(body, WEB_BUFFER_SIZE,
      "{\"id\":\"%s\",\"name\":\"STM32 Stock Ticker\",\"type\":\"nucleo_stock_ticker\","
      "\"fw\":\"%s\",\"webUiPath\":\"/\",\"capabilities\":[\"web_ui\",\"settings\",\"state\"]}",
      id, APP_FW_VERSION);
  send_json(client, body, (size_t)length);
}

static const char *session_name(stock_session_t session)
{
  switch (session)
  {
    case STOCK_SESSION_PRE:     return "PRE";
    case STOCK_SESSION_REGULAR: return "REGULAR";
    case STOCK_SESSION_POST:    return "POST";
    case STOCK_SESSION_CLOSED:  return "CLOSED";
    default:                    return NULL;
  }
}

static void send_api_state(net_conn_t *client)
{
  char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH];
  stock_snapshot_t stocks[APP_MAX_SYMBOLS];
  size_t symbol_count = settings_get_symbols(symbols);
  size_t stock_count = stock_data_get_all(stocks);
  char *body = WEB_BUFFER_ADDR;
  size_t used = append(body, 0, "{\"quotes\":[");
  stock_session_t session = STOCK_SESSION_UNKNOWN;
  for (size_t i = 0; i < symbol_count; ++i)
  {
    const stock_snapshot_t *found = NULL;
    for (size_t j = 0; j < stock_count; ++j)
    {
      if (strcmp(symbols[i], stocks[j].symbol) == 0) found = &stocks[j];
    }
    char item[200];
    if (found != NULL && found->fresh)
    {
      char price[20], change[20];
      format_decimal_2(price, sizeof(price), found->last, 0);
      format_decimal_2(change, sizeof(change), found->change_pct, 0);
      snprintf(item, sizeof(item), "%s{\"symbol\":\"%s\",\"price\":%s,\"change_pct\":%s,\"fresh\":true}",
               i == 0 ? "" : ",", symbols[i], price, change);
      if (found->session != STOCK_SESSION_UNKNOWN) session = found->session;
    }
    else
    {
      snprintf(item, sizeof(item), "%s{\"symbol\":\"%s\",\"price\":null,\"change_pct\":null,\"fresh\":false}",
               i == 0 ? "" : ",", symbols[i]);
    }
    used = append(body, used, item);
  }
  used = append(body, used, "]");
  const char *market = session_name(session);
  if (market != NULL)
  {
    char tail[40];
    snprintf(tail, sizeof(tail), ",\"market_state\":\"%s\"", market);
    used = append(body, used, tail);
  }
  used = append(body, used, "}");
  body[used] = '\0';
  send_json(client, body, used);
}

/* True when no password is configured or the request carries the right
 * "Authorization: Basic base64(admin:<password>)" header. */
static bool authorized(const char *request)
{
  static char expected[96];
  if (ADMIN_PASSWORD[0] == '\0') return true;
  if (expected[0] == '\0')
  {
    char plain[72];
    int plain_length = snprintf(plain, sizeof(plain), "admin:%s", ADMIN_PASSWORD);
    size_t written = 0;
    if (plain_length <= 0 || (size_t)plain_length >= sizeof(plain) ||
        mbedtls_base64_encode((unsigned char *)expected, sizeof(expected) - 1U,
                              &written, (const unsigned char *)plain,
                              (size_t)plain_length) != 0)
    {
      return false;   /* misconfigured (too long): fail closed */
    }
    expected[written] = '\0';
  }
  const char *end = strstr(request, "\r\n\r\n");
  for (const char *line = strstr(request, "\r\n"); line != NULL && line < end;
       line = strstr(line + 2, "\r\n"))
  {
    if (strncasecmp(line + 2, "Authorization: Basic ", 21) == 0)
    {
      const char *value = line + 23;
      size_t length = strlen(expected);
      return strncmp(value, expected, length) == 0 &&
             (value[length] == '\r' || value[length] == ' ');
    }
  }
  return false;
}

static void handle_client(net_conn_t *client)
{
  char request[1536];
  int received = receive_request(client, request, sizeof(request));
  if (received <= 0) return;

  if (strncmp(request, "GET /api/device-info ", 21) == 0)
  {
    send_api_info(client);
    return;
  }
  if (strncmp(request, "GET /api/state ", 15) == 0)
  {
    send_api_state(client);
    return;
  }

  if (!authorized(request))
  {
    static const char denied[] =
        "HTTP/1.1 401 Unauthorized\r\n"
        "WWW-Authenticate: Basic realm=\"Stock Ticker\", charset=\"UTF-8\"\r\n"
        "Content-Type: text/plain\r\nContent-Length: 14\r\n"
        "Connection: close\r\n\r\nLogin required";
    send_all(client, denied, sizeof(denied) - 1U);
    return;
  }

  if (strncmp(request, "POST /add ", 10) == 0)
  {
    char *symbol = form_value(request, "symbol");
    if (symbol != NULL) settings_add_symbol(symbol);
  }
  else if (strncmp(request, "POST /delete ", 13) == 0)
  {
    char *index = form_value(request, "i");
    if (index != NULL) settings_delete_symbol((size_t)strtoul(index, NULL, 10));
  }
  else if (strncmp(request, "POST /shares ", 13) == 0)
  {
    /* Extract qty BEFORE i: form_value() null-terminates the value at its
     * trailing '&', which would cut the body off after "i=N" and hide the
     * qty field. qty is the last field, so reading it first mutates nothing. */
    char *quantity = form_value(request, "qty");
    char *index = form_value(request, "i");
    if (quantity != NULL && index != NULL)
    {
      settings_set_shares((size_t)strtoul(index, NULL, 10),
                          strtof(quantity, NULL));
    }
  }
  else if (strncmp(request, "POST /alerts ", 13) == 0)
  {
    /* Same trap as /shares: form_value() null-terminates at the trailing
     * '&', so fields must be read back-to-front or the earlier read hides
     * the later ones. Body order is i, above, below. */
    char *below = form_value(request, "below");
    char *above = form_value(request, "above");
    char *index = form_value(request, "i");
    if (index != NULL)
    {
      settings_set_alert((size_t)strtoul(index, NULL, 10),
                         above != NULL ? strtof(above, NULL) : 0.0f,
                         below != NULL ? strtof(below, NULL) : 0.0f);
    }
  }
  else if (strncmp(request, "POST /token ", 12) == 0)
  {
    char *token = form_value(request, "token");
    if (token != NULL) settings_set_api_token(token);
  }
  else if (strncmp(request, "POST /settings ", 15) == 0)
  {
    char *refresh = form_value(request, "refresh_s");
    if (refresh != NULL)
    {
      settings_set_refresh_seconds((uint32_t)strtoul(refresh, NULL, 10));
    }
  }

  if (strncmp(request, "POST ", 5) == 0)
  {
    /* Send the browser back to the page. Answering the POST with the page
     * itself made a plain refresh repeat it, and repeating "delete row 2"
     * removed the next symbol as well. */
    static const char done[] =
        "HTTP/1.1 303 See Other\r\nLocation: /\r\nContent-Length: 0\r\n"
        "Connection: close\r\n\r\n";
    send_all(client, done, sizeof(done) - 1U);
    return;
  }

  size_t body_length = append_symbols_page(WEB_BUFFER_ADDR);
  char header[180];
  int header_length = snprintf(header, sizeof(header),
      "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %u\r\n"
      "Connection: close\r\nCache-Control: no-store\r\n\r\n",
      (unsigned)body_length);
  send_all(client, header, (size_t)header_length);
  send_all(client, WEB_BUFFER_ADDR, body_length);
}

void StartWebTask(void const *argument)
{
  (void)argument;
  settings_storage_load();

  net_server_t server = { .kind = NET_LINK_NONE, .id = -1 };
  net_link_kind_t serving = NET_LINK_NONE;

  for (;;)
  {
    settings_flush_pending();   /* deferred saves; this loop wakes at least 1/s */
    net_link_kind_t active = net_link_active();

    /* The listener belongs to one link. When Ethernet comes or goes we tear
     * it down and re-open on whatever is carrying traffic now, so the admin
     * page follows the board rather than dying with the cable. */
    if (active != serving)
    {
      if (serving != NET_LINK_NONE)
      {
        net_server_close(&server);
        serving = NET_LINK_NONE;
      }

      if (active == NET_LINK_NONE)
      {
        osDelay(500);
        continue;
      }

      if (net_server_open(&server, 80) != 0)
      {
        printf("[web] cannot listen on port 80 over %s\r\n",
               net_link_name(active));
        osDelay(2000);
        continue;
      }

      serving = active;
      net_link_status_t status;
      net_link_get_status(&status);
      printf("[web] admin ready over %s: http://%s/\r\n",
             net_link_name(active), status.ip);
    }

    /* A bounded accept is what lets this loop notice a link change; it is
     * not a busy-wait, the task sleeps inside it. */
    net_conn_t client;
    if (net_server_accept(&server, &client, 1000U) == 0)
    {
      client.timeout_ms = WEB_FIRST_BYTE_TIMEOUT_MS;
      handle_client(&client);
      net_conn_close(&client);
    }
  }
}
