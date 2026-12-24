#pragma once

#if defined(__GNUC__) || defined(__clang__)
#define GEMINI_MODULE_EXPORT __attribute__((visibility("default")))
#else
#define GEMINI_MODULE_EXPORT
#endif
