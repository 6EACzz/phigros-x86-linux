// HarmonyOS <ohaudio/native_audiorenderer.h> -> guest compat.
//
// Split out from the builder header because that is how the adapter includes it
// (`#include <ohaudio/native_audiorenderer.h>` for the renderer verbs,
// `#include <ohaudio/native_audiostreambuilder.h>` for the builder).  All the
// renderer declarations live in native_audiostreambuilder.h to keep one
// definition; this header exists so the original include lines keep working.
#pragma once

#include "ohaudio/native_audiostreambuilder.h"
