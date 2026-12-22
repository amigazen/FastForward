#include <codecs/lib/codeclib.h>

#define fixed32         int32_t
#ifdef FF_WMA_NO_INT64 /* FastForward */
#define fixed64         ffw64
#else
#define fixed64         int64_t
#endif

