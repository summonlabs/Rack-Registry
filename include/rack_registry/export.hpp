// Rack Registry - public export macro.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#pragma once

// Rack Registry builds as a static library by default. When it is built as a
// shared library the definition RACK_REGISTRY_SHARED is set for consumers of
// the exported CMake target, and RACK_REGISTRY_BUILDING is set while building
// the library itself.

#if defined(_WIN32) || defined(__CYGWIN__)
// The shared library exports every symbol (WINDOWS_EXPORT_ALL_SYMBOLS). Marking
// whole classes with dllexport would also claim to export their standard library
// members.
#define RACK_REGISTRY_API
#else
#if defined(RACK_REGISTRY_SHARED) && defined(RACK_REGISTRY_BUILDING)
#define RACK_REGISTRY_API __attribute__((visibility("default")))
#else
#define RACK_REGISTRY_API
#endif
#endif
