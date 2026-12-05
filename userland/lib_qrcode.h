#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * lib_qrcode - tiny QR code generator (byte mode, versions 1-40).
 *
 * Usage:
 *   static uint8_t qr[QR_BUFFER_SIZE];
 *   int size = qrcode_encode("https://example.com", QR_ECC_MEDIUM, qr);
 *   if (size > 0) {
 *       for (int y = 0; y < size; y++)
 *           for (int x = 0; x < size; x++)
 *               if (qrcode_get_module(qr, size, x, y)) { ...draw dark pixel... }
 *   }
 *
 * Draw it with a quiet zone of at least 4 light modules around it.
 */

#define QR_VERSION_MIN   1
#define QR_VERSION_MAX   40
#define QR_SIZE_MAX      177                       /* modules per side at v40 */
#define QR_BUFFER_SIZE   (QR_SIZE_MAX * QR_SIZE_MAX)

/* Error correction level */
#define QR_ECC_LOW       0   /* ~7%  */
#define QR_ECC_MEDIUM    1   /* ~15% */
#define QR_ECC_QUARTILE  2   /* ~25% */
#define QR_ECC_HIGH      3   /* ~30% */

/* Errors (returned negative) */
#define QR_E_INVAL      -1
#define QR_E_TOOLONG    -2   /* data does not fit in version 40 */
#define QR_E_NOMEM      -3

/*
 * Encode a NUL-terminated string. 'modules' must hold QR_BUFFER_SIZE bytes.
 * Returns the side length in modules (21..177), or a negative QR_E_* code.
 */
int qrcode_encode(const char *text, int ecc, uint8_t *modules);

/* Same, for arbitrary bytes. */
int qrcode_encode_data(const uint8_t *data, size_t len, int ecc, uint8_t *modules);

/* Returns 1 for a dark module, 0 for light (or if x/y is out of range). */
int qrcode_get_module(const uint8_t *modules, int size, int x, int y);