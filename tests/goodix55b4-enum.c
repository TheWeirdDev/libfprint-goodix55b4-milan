/*
 * Lists the devices libfprint finds as "<driver> <usb id>" lines. Run under
 * umockdev (tests/test_usb_ids.py) to check which driver a USB ID binds to
 * without any hardware: enumeration only reads sysfs and descriptors, and
 * the goodix55b4 driver has no probe step that talks to the device.
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or (at
 * your option) any later version.
 */
#include <fprint.h>
#include <stdio.h>

int
main (void)
{
  g_autoptr(FpContext) ctx = fp_context_new ();
  GPtrArray *devices = fp_context_get_devices (ctx);

  for (guint i = 0; i < devices->len; i++)
    {
      FpDevice *dev = g_ptr_array_index (devices, i);

      printf ("%s %s\n", fp_device_get_driver (dev), fp_device_get_name (dev));
    }
  printf ("count %u\n", devices->len);
  return 0;
}
