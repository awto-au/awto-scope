#ifndef FW_VERSION_H
#define FW_VERSION_H
/* Build identity: git describe and date come from aw2_version.h (regenerated every build). */
#include <stddef.h>

extern const char fw_ver_git[];   /* git describe --always --dirty */
extern const char fw_ver_idn[];   /* "aw2-<git>": *IDN? version field */
extern const char fw_ver_date[];  /* UTC build date */
extern const char fw_ver_str[];   /* "aw2 <git> <date>" */

/* First 8 bytes of the MCUboot SHA-256 of the running slot0 image as hex; "none" without an image header. */
void fw_image_id(char *buf, size_t n);

#endif
