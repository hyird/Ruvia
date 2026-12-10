#pragma once

#ifndef RUVIA_LIFETIMEBOUND
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[clang::lifetimebound]]
#elif __has_cpp_attribute(msvc::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[msvc::lifetimebound]]
#elif __has_cpp_attribute(gnu::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[gnu::lifetimebound]]
#else
#define RUVIA_LIFETIMEBOUND
#endif
#else
#define RUVIA_LIFETIMEBOUND
#endif
#endif

#ifndef RUVIA_LIFETIME_CAPTURE_BY_THIS
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetime_capture_by_this)
#define RUVIA_LIFETIME_CAPTURE_BY_THIS [[clang::lifetime_capture_by_this]]
#elif __has_cpp_attribute(clang::lifetime_capture_by)
#define RUVIA_LIFETIME_CAPTURE_BY_THIS [[clang::lifetime_capture_by(this)]]
#else
#define RUVIA_LIFETIME_CAPTURE_BY_THIS
#endif
#else
#define RUVIA_LIFETIME_CAPTURE_BY_THIS
#endif
#endif
