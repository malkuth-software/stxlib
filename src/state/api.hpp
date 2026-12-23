#pragma once

// The accessors' linkage. STXLIB_STATE_BUILDING is defined only while the
// shared stxlib_state is compiled (CMakeLists.txt): a static archive's
// objects carry no dllexport, so the module that links it exports none of
// these names on Windows.
#if defined(_WIN32)
#if defined(STXLIB_STATE_BUILDING)
#define STXLIB_STATE_API __declspec(dllexport)
#elif defined(STXLIB_STATE_SHARED)
#define STXLIB_STATE_API __declspec(dllimport)
#else
#define STXLIB_STATE_API
#endif
#elif defined(STXLIB_STATE_PRIVATE)
// A private state (STXLIB_STATE_PRIVATE, CMakeLists.txt): a guest module
// inside another program (GUI.Forms' guest UI) keeps its own copy, which
// no other module may bind, so the accessors are hidden with the rest of
// STXlib. Two guests of different STXlib versions in one process then
// never meet (owner ruling A, 2026-12-21: "private. always private.").
#define STXLIB_STATE_API __attribute__((visibility("hidden")))
#else
#define STXLIB_STATE_API __attribute__((visibility("default")))
#endif
