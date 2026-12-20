#ifndef LR_IPV6_PROBE_ARCH_CC_H
#define LR_IPV6_PROBE_ARCH_CC_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef LITTLE_ENDIAN
#define LITTLE_ENDIAN 1234
#define BIG_ENDIAN 4321
#endif
#ifndef BYTE_ORDER
#define BYTE_ORDER LITTLE_ENDIAN
#endif

#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { \
    fprintf(stderr, "lwip assert failed: %s (%s:%d)\n", x, __FILE__, __LINE__); \
    abort(); \
} while (0)
#define LWIP_ERROR(message, expression, handler) do { \
    if (!(expression)) { \
        fprintf(stderr, "lwip error: %s (%s:%d)\n", message, __FILE__, __LINE__); \
        handler; \
    } \
} while (0)

#define LWIP_RAND() ((u32_t)rand())

#endif /* LR_IPV6_PROBE_ARCH_CC_H */
