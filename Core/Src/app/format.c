#include "app/format.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

void format_decimal_2(char *buffer, size_t buffer_size, float value,
                      int include_sign)
{
  char sign = '\0';
  bool negative = value < 0.0f;
  if (negative) value = -value;
  if (!(value < 4.0e9f)) value = 4.0e9f;   /* NaN and overflow */

  /* Split before scaling: value * 100 stops fitting 32 bits at 42.9 million,
   * which a large holding or a high-priced index can reach. */
  uint32_t whole = (uint32_t)value;
  uint32_t fraction = (uint32_t)((value - (float)whole) * 100.0f + 0.5f);
  if (fraction >= 100U)
  {
    fraction -= 100U;
    ++whole;
  }
  if (negative && (whole != 0U || fraction != 0U)) sign = '-';   /* no "-0.00" */
  else if (include_sign) sign = '+';

  if (sign != '\0')
  {
    snprintf(buffer, buffer_size, "%c%lu.%02lu", sign,
             (unsigned long)whole, (unsigned long)fraction);
  }
  else
  {
    snprintf(buffer, buffer_size, "%lu.%02lu",
             (unsigned long)whole, (unsigned long)fraction);
  }
}
