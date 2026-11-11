// What PacketVideo's AAC decoder (third_party/pv-aacdec) takes from OpenCORE's
// OS layer: the integer types and three macros. The decoder is built
// without the rest of OpenCORE.
#ifndef UVC_PVAAC_OSCL_BASE_H
#define UVC_PVAAC_OSCL_BASE_H

#include <stdbool.h>
#include <stdint.h>

typedef int8_t int8;
typedef uint8_t uint8;
typedef int16_t int16;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;

#define OSCL_IMPORT_REF
#define OSCL_EXPORT_REF
#define OSCL_UNUSED_ARG(x) (void)(x)

#endif
