#pragma once

// Minimal compatibility surface for the vendored NLSay interpreter. Turbo-agent
// is Windows-only and does not pull the larger CJ Base library; only the aliases
// and standard headers NLSay actually uses are provided here.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using real = double;
using str = std::string;
using wstr = std::wstring;
using str_v = std::string_view;
using wstr_v = std::wstring_view;

template <class T, class Alloc = std::allocator<T>>
using arr = std::vector<T, Alloc>;

template <class T, size_t N>
using srr = std::array<T, N>;

template <class T, class Alloc = std::allocator<T>>
using deq = std::deque<T, Alloc>;

template <class K, class V,
          class Hasher = std::hash<K>,
          class Keyeq = std::equal_to<K>,
          class Alloc = std::allocator<std::pair<const K, V>>>
using dic = std::unordered_map<K, V, Hasher, Keyeq, Alloc>;

using int64 = std::int64_t;
using uint64 = std::uint64_t;
using INT64 = std::int64_t;
using UINT64 = std::uint64_t;
