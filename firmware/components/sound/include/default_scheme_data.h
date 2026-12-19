#ifndef DEFAULT_SCHEME_DATA_H
#define DEFAULT_SCHEME_DATA_H

#include <stddef.h>

/* Built-in "ChME3 Locomotive" sound graph, embedded from
 * components/sound/data/default_scheme.json (generated from the sound editor
 * default project). The `assets` manifest is empty: the device builds it from
 * installed WAVs. The blob is not NUL-terminated; always use the length. */
const char *default_scheme_blob(size_t *length);

#endif
