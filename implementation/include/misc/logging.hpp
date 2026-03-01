#pragma once

#if (defined(NDEBUG) || !defined(LOG_LEVEL)) && (!defined(DECODE_TRACE))

  #define LOG_TRACE(...)   ((void)0)
  #define LOG_TRACE_FMT(...)   ((void)0)

  #define LOG_DEBUG(...)   ((void)0)
  #define LOG_DEBUG_FMT(...)   ((void)0)

  #define LOG_INFO(...)    ((void)0)
  #define LOG_INFO_FMT(...)    ((void)0)

  #define LOG_WARN(...)    ((void)0)
  #define LOG_WARN_FMT(...)    ((void)0)

  #define LOG_ERROR(...)   ((void)0)
  #define LOG_ERROR_FMT(...)   ((void)0)

#else
  #include <iostream>
  #include <string>
  #include <format>
  #include <source_location>
  #include <type_traits>
  #include <chrono>
  #include <mutex>
  #include <thread>
  #include <sstream>
  #include <utility>
  #include <tuple>

  #include "misc/type_system.hpp"
  namespace logging {
    namespace detail {
      // The five log levels
      enum class LogLevel : int {
          trace = 0,
          debug,
          info,
          warn,
          error,
          off
      };

      // Map an integer macro to our enum
      #if defined(LOG_LEVEL)
          static constexpr LogLevel build_log_level = 
            static_cast<LogLevel>(LOG_LEVEL);
      #else
          static constexpr LogLevel build_log_level = LogLevel::off;
      #endif

      // Convert enum to string
      inline constexpr char const* to_string(LogLevel lvl) noexcept {
          switch (lvl) {
          case LogLevel::trace: return "TRACE  ";
          case LogLevel::debug: return "DEBUG  ";
          case LogLevel::info:  return "INFO   ";
          case LogLevel::warn:  return "WARN   ";
          case LogLevel::error: return "ERROR  ";
          default:              return "UNKNOWN";
          }
      }
    } // namespace detail
    struct Logger {
      private:
        // One global mutex for atomic writes to the sink
        static std::mutex& _mutex() noexcept {
          static std::mutex m;
          return m;
        }

        // Helper: join variadic args with a separator using streaming.
        template <class... Args>
        static std::string join_with(std::string const& sep, Args&&... args) {
          std::ostringstream oss;
          bool first = true;
          ( (oss << (std::exchange(first, false) ? "" : sep) << std::forward<Args>(args)), ... );
          return oss.str();
        }

      public:
        template<detail::LogLevel L, class... Args>
        static void _log_fmt(std::source_location const& loc,
                            std::string_view fmt,
                            Args&&... args)
        {
          if constexpr (L >= detail::build_log_level) {
            auto  now       = std::chrono::system_clock::now();
            auto  timestamp = std::format("{:%Y-%m-%d %H:%M:%S}", now);
            auto  tid       = std::this_thread::get_id();

            std::string msg;
            if constexpr (sizeof...(Args) == 0) {
              msg.assign(fmt.begin(), fmt.end());
            } else {
              // Bind pack to lvalues so make_format_args can take refs
              auto pack = std::make_tuple(std::forward<Args>(args)...);
              msg = std::vformat(fmt,
                    std::apply([](auto&... a){ return std::make_format_args(a...); }, pack));
            }

            std::scoped_lock lock(_mutex());
            std::cout
              << '[' << detail::to_string(L) << "] "
              << '(' << timestamp << ") "
              << "(tid " << tid << ") "
              << loc.file_name() << ':' << loc.line() << ' '
              << msg << '\n';
          }
        }

        template<detail::LogLevel L, class... Args>
        static void _log(std::source_location const& loc,
                        std::string const& sep,
                        Args&&... args)
        {
          if constexpr (L >= detail::build_log_level) {
            auto  now       = std::chrono::system_clock::now();
            auto  timestamp = std::format("{:%Y-%m-%d %H:%M:%S}", now);
            auto  tid       = std::this_thread::get_id();

            // If you prefer your own expander, replace the next line with:
            // auto msg = tuddbs::expand_args(std::forward<Args>(args)...);
            auto  msg = join_with(sep, std::forward<Args>(args)...);

            std::scoped_lock lock(_mutex());
            std::cout
              << '[' << detail::to_string(L) << "] "
              << '(' << timestamp << ") "
              << "(tid " << tid << ") "
              << loc.file_name() << ':' << loc.line() << ' '
              << msg << '\n';
          }
        }
    };
  }
  #define LOG_TRACE_FMT(...) \
    logging::Logger::_log_fmt<logging::detail::LogLevel::trace>(std::source_location::current(), __VA_ARGS__)
  #define LOG_TRACE(...) \
    logging::Logger::_log<logging::detail::LogLevel::trace>(std::source_location::current(), __VA_ARGS__)
  
  #define LOG_DEBUG_FMT(...) \
    logging::Logger::_log_fmt<logging::detail::LogLevel::debug>(std::source_location::current(), __VA_ARGS__)
  #define LOG_DEBUG(...) \
    logging::Logger::_log<logging::detail::LogLevel::debug>(std::source_location::current(), __VA_ARGS__)

  #define LOG_INFO_FMT(...) \
    logging::Logger::_log_fmt<logging::detail::LogLevel::info>(std::source_location::current(), __VA_ARGS__)
  #define LOG_INFO(...) \
    logging::Logger::_log<logging::detail::LogLevel::info>(std::source_location::current(), __VA_ARGS__)

  #define LOG_WARN_FMT(...) \
    logging::Logger::_log_fmt<logging::detail::LogLevel::warn>(std::source_location::current(), __VA_ARGS__)
  #define LOG_WARN(...) \
    logging::Logger::_log<logging::detail::LogLevel::warn>(std::source_location::current(), __VA_ARGS__)

  #define LOG_ERROR_FMT(...) \
    logging::Logger::_log_fmt<logging::detail::LogLevel::error>(std::source_location::current(), __VA_ARGS__)
  #define LOG_ERROR(...) \
    logging::Logger::_log<logging::detail::LogLevel::error>(std::source_location::current(), __VA_ARGS__)
#endif

#include <iostream>
#include <fstream>
#include <string>

class ScopedCoutSilencer {
    std::streambuf* old_buf{};
    std::ofstream dev_null;

public:
    ScopedCoutSilencer() {
        dev_null.open("/dev/null");
        old_buf = std::cout.rdbuf(dev_null.rdbuf());
    }

    // non-copyable
    ScopedCoutSilencer(const ScopedCoutSilencer&) = delete;
    ScopedCoutSilencer& operator=(const ScopedCoutSilencer&) = delete;

    // restore when leaving scope
    ~ScopedCoutSilencer() {
        if (old_buf) {
            std::cout.rdbuf(old_buf);
        }
    }
};



#include <ostream>
#include <sstream>
#include <iomanip>
#include <mutex>
#include <string>
#include <type_traits>

// Global print lock (header-safe via `inline`)
namespace debug_pp {
inline std::mutex io_mutex;

struct IoLock {
    std::unique_lock<std::mutex> lk;
    IoLock() : lk(io_mutex) {}
};

// helper: snapshot-then-print to avoid interleaved output
template <class Dumpable>
std::ostream& print(std::ostream& os, Dumpable const& v) {
    std::ostringstream tmp;
    v.dump(tmp);
    IoLock _; // serialize the final write
    os << tmp.str();
    return os;
}

// atomic load helpers
template <class T>
inline T ld_acq(std::atomic<T> const& a) noexcept {
    return a.load(std::memory_order_acquire);
}
} // namespace debug_pp