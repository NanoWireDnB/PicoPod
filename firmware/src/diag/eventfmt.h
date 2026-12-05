// Text rendering of log records for the on-device event view (host tool: tools/plog.py).
#pragma once

#include <stdint.h>
#include "log/flashlog.h"

// Writes one line (without newline) for the record; returns characters written.
int eventfmt_record(char *out, int size, const plog_hdr_t *h, const uint8_t *payload);

const char *eventfmt_type_name(uint8_t type);
