/*
 * glib.h — minimal shim for the QNX build.
 *
 * Several CoreUtils files #include <glib.h> but (verified) use no glib symbols
 * on this build except a couple of g* scalar typedefs. Stock 2q libairplay does
 * NOT link glib, so we satisfy the include with typedefs only. If a later phase
 * pulls a real g_* function, replace this with the real glib or add the symbol.
 */
#ifndef GLIB_SHIM_H
#define GLIB_SHIM_H

#include <stdint.h>
#include <stddef.h>

typedef int            gboolean;
typedef char           gchar;
typedef unsigned char  guchar;
typedef short          gshort;
typedef unsigned short gushort;
typedef int            gint;
typedef unsigned int   guint;
typedef long           glong;
typedef unsigned long  gulong;
typedef float          gfloat;
typedef double         gdouble;
typedef void          *gpointer;
typedef const void    *gconstpointer;
typedef size_t         gsize;
typedef ptrdiff_t      gssize;

typedef int8_t   gint8;   typedef uint8_t  guint8;
typedef int16_t  gint16;  typedef uint16_t guint16;
typedef int32_t  gint32;  typedef uint32_t guint32;
typedef int64_t  gint64;  typedef uint64_t guint64;

#ifndef TRUE
#define TRUE  1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#endif /* GLIB_SHIM_H */
