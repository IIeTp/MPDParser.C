#ifndef MPD_HLS_MASTER_INTERNAL_H
#define MPD_HLS_MASTER_INTERNAL_H

#include "mpd_hls.h"

void hls_master_project_fields(const uint8_t *source, int32_t length, bool rendition, hls_master_fields *output);

#endif
