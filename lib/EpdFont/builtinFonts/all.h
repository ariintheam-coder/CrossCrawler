#pragma once

// PlatformIO shares immutable generated tables. Standalone/host builds can
// use the original face headers, which also remain the input to the font IDs.
#ifdef CROSSDINK_SHARED_BUILTIN_FONT_TABLES
#include <BuiltinFontsShared.generated.h>
#else
#include <builtinFonts/all_faces.h>
#endif
