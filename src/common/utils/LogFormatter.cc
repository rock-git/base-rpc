// Replaces 3FS's folly.patch logging changes: hf3fs log format as the default formatter of "stream" handlers.
#include <fmt/chrono.h>
#include <fmt/core.h>
#include <folly/MapUtil.h>
#include <folly/logging/LogConfig.h>
#include <folly/logging/LogFormatter.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/StandardLogHandler.h>
#include <folly/logging/StandardLogHandlerFactory.h>
#include <folly/logging/StreamHandlerFactory.h>
#include <folly/system/ThreadId.h>
#include <folly/system/ThreadName.h>

namespace hf3fs {
namespace {
using namespace folly;

class Hf3fsLogFormatter : public LogFormatter {
 public:
  std::string formatMessage(const LogMessage &message, const LogCategory *) override;
};

std::string_view getLevelName(LogLevel level) {
  if (level < LogLevel::INFO) {
    return "DEBUG";
  } else if (level < LogLevel::WARN) {
    return "INFO";
  } else if (level < LogLevel::ERR) {
    return "WARNING";
  } else if (level < LogLevel::CRITICAL) {
    return "ERROR";
  } else if (level < LogLevel::DFATAL) {
    return "CRITICAL";
  }
  return "FATAL";
}

auto localtime(std::chrono::system_clock::time_point ts) {
  return fmt::localtime(std::chrono::system_clock::to_time_t(ts));
}

std::string Hf3fsLogFormatter::formatMessage(const LogMessage &message, const LogCategory * /*handlerCategory*/) {
  // this implementation (except the thread_local optimization) takes from GlogStyleFormatter.
  thread_local auto cachedSeconds =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::time_point().time_since_epoch());
  thread_local std::string cachedDateTimeStr;
  thread_local uint64_t cachedThreadId = 0;
  thread_local std::string cachedThreadIdStr;
  thread_local Optional<std::string> currentThreadName;
  thread_local auto currentOsThreadId = getOSThreadID();

  auto timestamp = message.getTimestamp();

  // NOTE: assume nobody will change the time zone in runtime
  static const auto timeZoneStr = fmt::format("{:%Ez}", localtime(timestamp));

  // Get the local time info
  auto timeSinceEpoch = timestamp.time_since_epoch();
  auto epochSeconds = std::chrono::duration_cast<std::chrono::seconds>(timeSinceEpoch);
  auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(timeSinceEpoch) - epochSeconds;

  if (cachedSeconds != epochSeconds) {
    cachedSeconds = epochSeconds;
    cachedDateTimeStr = fmt::format("{:%FT%H:%M:%S}", localtime(timestamp));
  }

  std::string_view threadName;
  {
    if (!currentThreadName) {
      currentThreadName = getCurrentThreadName();
    }

    auto tid = message.getThreadID();
    if (tid == currentOsThreadId && currentThreadName) {
      threadName = *currentThreadName;
    }

    if (tid != cachedThreadId) {
      cachedThreadId = tid;
      cachedThreadIdStr = fmt::format("{:5d}", tid);
    }
  }

  auto basename = message.getFileBaseName();
  auto header = fmt::format("[{}.{:09d}{} {}:{} {}:{} {}] ",
                            cachedDateTimeStr,
                            nsecs.count(),
                            timeZoneStr,
                            threadName,
                            cachedThreadIdStr,
                            basename,
                            message.getLineNumber(),
                            getLevelName(message.getLevel()));

  // Format the data into a buffer.
  std::string buffer;
  StringPiece msgData{message.getMessage()};
  if (message.containsNewlines()) {
    // If there are multiple lines in the log message, add a header
    // before each one.

    buffer.reserve(((header.size() + 1) * message.getNumNewlines()) + msgData.size());

    size_t idx = 0;
    while (true) {
      auto end = msgData.find('\n', idx);
      if (end == StringPiece::npos) {
        end = msgData.size();
      }

      buffer.append(header);
      auto line = msgData.subpiece(idx, end - idx);
      buffer.append(line.data(), line.size());
      buffer.push_back('\n');

      if (end == msgData.size()) {
        break;
      }
      idx = end + 1;
    }
  } else {
    buffer.reserve(header.size() + msgData.size());
    buffer.append(header);
    buffer.append(msgData.data(), msgData.size());
    buffer.push_back('\n');
  }

  return buffer;
}

class Hf3fsFormatterFactory : public StandardLogHandlerFactory::FormatterFactory {
 public:
  bool processOption(StringPiece, StringPiece) override { return false; }
  std::shared_ptr<LogFormatter> createFormatter(const std::shared_ptr<LogWriter> &) override {
    return std::make_shared<Hf3fsLogFormatter>();
  }
};

// Same as folly's "stream" handler, but defaults to (and accepts) formatter=hf3fs.
class StreamHandlerFactory : public LogHandlerFactory {
 public:
  StringPiece getType() const override { return "stream"; }
  std::shared_ptr<LogHandler> createHandler(const Options &options) override {
    folly::StreamHandlerFactory::WriterFactory writerFactory;
    auto *formatter = get_ptr(options, "formatter");
    if (formatter && *formatter != "hf3fs") {
      return StandardLogHandlerFactory::createHandler(getType(), &writerFactory, options);
    }
    Hf3fsFormatterFactory formatterFactory;
    return StandardLogHandlerFactory::createHandler(getType(), &writerFactory, &formatterFactory, options);
  }
};
}  // namespace
}  // namespace hf3fs

namespace folly {
// Overrides folly's weak default (LoggerDB.cpp), so even logs before main() use the hf3fs format.
void initializeLoggerDB(LoggerDB &db) {
  db.registerHandlerFactory(std::make_unique<hf3fs::StreamHandlerFactory>());
  db.updateConfig(LogConfig({{"default", LogHandlerConfig("stream", {{"stream", "stderr"}, {"async", "false"}})}},
                            {{"", LogCategoryConfig(kDefaultLogLevel, false, {"default"})}}));
}
}  // namespace folly
