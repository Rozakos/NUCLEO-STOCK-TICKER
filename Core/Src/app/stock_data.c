#include "app/stock_data.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

static stock_snapshot_t snapshots[APP_MAX_SYMBOLS];
static size_t snapshot_count;
static uint32_t revision;
static char problem[STOCK_PROBLEM_LENGTH];

void stock_data_reset(void)
{
  taskENTER_CRITICAL();
  memset(snapshots, 0, sizeof(snapshots));
  snapshot_count = 0;
  ++revision;
  taskEXIT_CRITICAL();
}

void stock_data_publish(const stock_snapshot_t *snapshot)
{
  taskENTER_CRITICAL();
  size_t index;
  for (index = 0; index < snapshot_count; ++index)
  {
    if (strcmp(snapshots[index].symbol, snapshot->symbol) == 0)
    {
      break;
    }
  }
  if (index == snapshot_count && snapshot_count < APP_MAX_SYMBOLS)
  {
    ++snapshot_count;
  }
  if (index < APP_MAX_SYMBOLS)
  {
    snapshots[index] = *snapshot;
    ++revision;
  }
  taskEXIT_CRITICAL();
}

void stock_data_keep(char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH],
                     size_t count)
{
  taskENTER_CRITICAL();
  size_t kept = 0;
  for (size_t i = 0; i < snapshot_count; ++i)
  {
    for (size_t j = 0; j < count; ++j)
    {
      if (strcmp(snapshots[i].symbol, symbols[j]) == 0)
      {
        if (kept != i) snapshots[kept] = snapshots[i];
        ++kept;
        break;
      }
    }
  }
  snapshot_count = kept;
  ++revision;
  taskEXIT_CRITICAL();
}

uint32_t stock_data_revision(void)
{
  taskENTER_CRITICAL();
  uint32_t result = revision;
  taskEXIT_CRITICAL();
  return result;
}

void stock_data_set_problem(const char *text)
{
  taskENTER_CRITICAL();
  strncpy(problem, text, sizeof(problem) - 1U);
  problem[sizeof(problem) - 1U] = '\0';
  taskEXIT_CRITICAL();
}

void stock_data_get_problem(char out[STOCK_PROBLEM_LENGTH])
{
  taskENTER_CRITICAL();
  memcpy(out, problem, sizeof(problem));
  taskEXIT_CRITICAL();
}

bool stock_data_get(stock_snapshot_t *snapshot)
{
  bool available;

  taskENTER_CRITICAL();
  available = snapshot_count > 0U;
  if (available)
  {
    *snapshot = snapshots[snapshot_count - 1U];
  }
  taskEXIT_CRITICAL();

  return available;
}

bool stock_data_get_symbol(const char *symbol, stock_snapshot_t *snapshot)
{
  bool found = false;

  taskENTER_CRITICAL();
  for (size_t i = 0; i < snapshot_count; ++i)
  {
    if (strcmp(snapshots[i].symbol, symbol) == 0)
    {
      *snapshot = snapshots[i];
      found = true;
      break;
    }
  }
  taskEXIT_CRITICAL();

  return found;
}

size_t stock_data_get_all(stock_snapshot_t output[APP_MAX_SYMBOLS])
{
  taskENTER_CRITICAL();
  size_t count = snapshot_count;
  memcpy(output, snapshots, sizeof(snapshots));
  taskEXIT_CRITICAL();
  return count;
}
