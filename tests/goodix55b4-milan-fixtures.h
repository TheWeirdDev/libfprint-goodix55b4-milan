/*
 * In-memory Milan templates for the engine unit tests.
 *
 * Built with the engine's own codec: a type-12 header, N placeholder
 * feature elements that never parse, and an all-zero tail state (so the
 * match order names feature 0 for every slot). No sensor frames involved.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <glib.h>

#include "milan/milan.h"
#include "milan/print.h"

#define MILAN_TEST_LOG_DOMAIN "libfprint-goodix55b4"
#define MILAN_TEST_TAIL_STATE_SIZE 0x520

/* A feature element with a valid tag and length but no fields. */
static const guint8 milan_test_placeholder_element[5] = {
  0x95, 0x00, 0x00, 0x00, 0x00,
};

static inline GBytes *
milan_test_build_template (gsize feature_count)
{
  const guint8 *elements[GOODIX_MILAN_TEMPLATE_FEATURE_CAPACITY];
  gsize sizes[GOODIX_MILAN_TEMPLATE_FEATURE_CAPACITY];
  guint8 tail_state[MILAN_TEST_TAIL_STATE_SIZE] = { 0 };
  GoodixMilanTemplateMetadata metadata = {
    .sensor_type = GOODIX_MILAN_PRINT_SENSOR_TYPE,
    .maximum_features = GOODIX_MILAN_TEMPLATE_FEATURE_CAPACITY,
    .maximum_records = 150,
    .graph_reference_index = -1,
  };
  gsize capacity = 64 * 1024;
  g_autofree guint8 *packed = g_malloc0 (capacity);
  gsize packed_size = 0;

  g_assert_cmpuint (feature_count, >, 0);
  g_assert_cmpuint (feature_count, <=, GOODIX_MILAN_TEMPLATE_FEATURE_CAPACITY);
  for (gsize i = 0; i < feature_count; i++)
    {
      elements[i] = milan_test_placeholder_element;
      sizes[i] = sizeof (milan_test_placeholder_element);
    }
  g_assert_cmpint (goodix_milan_template_pack (
                     elements, sizes, feature_count, NULL, 0, &metadata,
                     tail_state, sizeof (tail_state), packed, capacity,
                     &packed_size), ==, 0);
  return g_bytes_new_take (g_steal_pointer (&packed), packed_size);
}

/* A copy of the template with its last byte flipped, which breaks the CRC. */
static inline GBytes *
milan_test_corrupt_template (GBytes *template)
{
  gsize size;
  const guint8 *data = g_bytes_get_data (template, &size);
  guint8 *corrupt = g_memdup2 (data, size);

  corrupt[size - 1] ^= 0xff;
  return g_bytes_new_take (corrupt, size);
}
