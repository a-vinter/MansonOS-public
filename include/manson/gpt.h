#ifndef MANSON_GPT_H
#define MANSON_GPT_H

#include <manson/volume.h>

enum gpt_discovery_result {
    GPT_DISCOVERY_VALID = 0,
    GPT_DISCOVERY_NOT_PRESENT,
    GPT_DISCOVERY_UNSUPPORTED,
    GPT_DISCOVERY_MALFORMED,
    GPT_DISCOVERY_IO_ERROR,
    GPT_DISCOVERY_INTERNAL_ERROR,
};

struct gpt_discovery_report {
    enum gpt_discovery_result result;
    const char *reason;
    size_t partition_count;
};

/*
 * Discovery is serialized because its bounded validation workspace is shared.
 * No child is published until the complete primary header and entry array have
 * passed validation.  INTERNAL_ERROR is an ownership/resource failure; all
 * other non-VALID results leave the whole-disk volume usable without children.
 */
enum gpt_discovery_result gpt_discover_and_publish(
    struct volume_handle whole_volume, struct volume_handle *children,
    size_t child_capacity, size_t *child_count,
    struct gpt_discovery_report *report);

const char *gpt_discovery_result_name(enum gpt_discovery_result result);
bool gpt_discovery_is_fatal(enum gpt_discovery_result result);
bool gpt_selftest(void);

#endif
