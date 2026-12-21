#pragma once

#include <memory>
#include <string>
#include <vector>

// CRT / LLNDAPI boundary contract for the x64 client. SDK declarations, typed
// fields and hooks bound to those declarations require /MD, release iterators
// and the SDK's shared allocation overrides. These checks cover the local ABI;
// the loader and build must supply the matching runtime and allocator.
// Allowed on that boundary: string/view and path, vector/array, map/set and
// unordered containers, optional/variant, unique/shared/weak pointers and
// function callbacks. This includes packet, stream, tag, item and skin members.
// Keep borrowed data within its owner's lifetime. Address-only calls require
// separate ABI checks and explicit return storage for nontrivial results.
#if !defined(_MSC_VER) || !defined(_DLL) || !defined(_M_X64)
#error The Windows client SDK requires the x64 dynamic runtime ABI.
#else
static_assert(_MSC_VER >= 1920 && _DLL != 0);
static_assert(_ITERATOR_DEBUG_LEVEL == 0);
static_assert(sizeof(void*) == 8);
static_assert(sizeof(std::string) == 32);
static_assert(sizeof(std::vector<void*>) == 24);
static_assert(sizeof(std::shared_ptr<void>) == 16);
#endif
