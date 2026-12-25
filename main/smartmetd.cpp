#include <cerrno>
#include <cstdint>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "AsyncServer.h"
#include "Server.h"
#include <boost/thread.hpp>
#include <gis/GdalRegister.h>
#include <macgyver/AnsiEscapeCodes.h>
#include <macgyver/AsyncTask.h>
#include <macgyver/AsyncTaskGroup.h>
#include <macgyver/Exception.h>
#include <macgyver/StaticCleanup.h>
#include <spine/ActiveRequests.h>
#include <spine/Backtrace.h>
#include <spine/Convenience.h>
#include <spine/HTTP.h>
#include <spine/Options.h>
#include <spine/Reactor.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <libconfig.h++>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// libdw from elfutils-devel provides more details than libbfd
#define BACKWARD_HAS_DW 1
#include "backward.h"

namespace
{
std::unique_ptr<SmartMet::Server::Server> server;
std::unique_ptr<SmartMet::Spine::Reactor> reactor;
std::unique_ptr<Fmi::AsyncTaskGroup> tasks;

std::atomic<int> last_signal(0);
static_assert(std::atomic<int>::is_always_lock_free);
// Keep the descriptor valid for the lifetime of the signal handlers.
const int signal_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

// Allowed core dump signals. Note that we choose to ignore SIGBUS though due to
// NFS problems, and SIGQUIT since we want to allow quitting via keyboard

std::vector<int> core_signals{SIGILL, SIGABRT, SIGFPE, SIGSYS, SIGSEGV, SIGXCPU, SIGXFSZ};

void crash_signal_handler(int sig)
{
  std::cout << "---------------------------------------------------------\n";
  std::cout << SmartMet::Spine::log_time_str() << " THE SYSTEM IS GOING DOWN (signal=" << sig
            << ")\n";
  std::cout << "---------------------------------------------------------\n";
  auto requests = reactor->getActiveRequests();
  for (const auto& request : requests)
  {
    std::cout << request.second.request.getURI() << "\n";
    std::cout << "---------------------------------------------------------\n";
  }
  static_cast<void>(signal(sig, SIG_DFL));
  static_cast<void>(raise(sig));
}

void signal_handler(int sig)
{
  const int saved_errno = errno;
  last_signal = sig;
  const std::uint64_t one = 1;
  const auto written = ::write(signal_fd, &one, sizeof(one));
  (void)written;
  errno = saved_errno;
}
// Block all signals except profiling
void block_signals()
{
  sigset_t signal_set;
  sigfillset(&signal_set);

  // Enable debugging
  sigdelset(&signal_set, SIGPROF);

  // Enable core dumps from fatal errors
  for (auto sig : core_signals)
    sigdelset(&signal_set, sig);

  pthread_sigmask(SIG_BLOCK, &signal_set, nullptr);
}

template <std::size_t maxCount>
class MaxEventFreq
{
 public:
  MaxEventFreq(std::size_t timeWindowInSec) : itsTimeWindowInSec(timeWindowInSec) {}

  void check()
  {
    std::scoped_lock lock(itsMutex);
    const auto now = std::chrono::steady_clock::now();
    const auto oldest = now - std::chrono::seconds(itsTimeWindowInSec);

    std::size_t i = 0;
    for (i = 0; i < itsCount && itsTimePoints[i] < oldest; ++i)
    {
    }

    for (std::size_t j = 0; j + i < itsCount; ++j)
    {
      itsTimePoints[j] = itsTimePoints[i + j];
    }

    itsCount -= i;
    if (itsCount >= maxCount)
      throw std::runtime_error("Too many errors in time window");

    itsTimePoints[itsCount++] = now;
  }

 private:
  std::mutex itsMutex;
  std::size_t itsCount = 0;
  std::size_t itsTimeWindowInSec;
  std::array<std::chrono::steady_clock::time_point, maxCount> itsTimePoints;
};

MaxEventFreq<10> maxEventFreq(60);

[[noreturn]] void bad_alloc_new_handler()
{
  using namespace SmartMet::Spine;

  // The logging below allocates memory too. If that fails, only throw: logging again would
  // recurse, and the locks taken for the logging may be held by this very thread.
  static thread_local bool logging = false;
  if (logging)
    throw std::bad_alloc();

  struct LoggingScope
  {
    LoggingScope() { logging = true; }
    ~LoggingScope() { logging = false; }
  } scope;

  // Too many out of memory errors in a short time: give up. The std::terminate handler logs.
  try
  {
    maxEventFreq.check();
  }
  catch (...)
  {
    std::cerr << "Too many out of memory errors in short time\n";
    std::terminate();
  }

  // Logging needs memory too. If it fails, the std::bad_alloc must still be thrown, so that
  // only the allocation which failed fails instead of the whole server. (The throw used to be
  // inside a function try block, whose handler caught it and terminated on every error.)
  try
  {
    // Print out the active requests. The allocation which failed may have been made while
    // holding the lock of the active requests, hence the lock must not be waited for.
    std::cout << log_time_str() << ANSI_BOLD_ON << ANSI_FG_RED
              << " Active requests at the time of throwing std::bad_alloc" << ANSI_BOLD_OFF
              << ANSI_FG_DEFAULT << '\n';
    const auto requests = reactor->tryGetActiveRequests();
    if (requests)
      std::cout << *requests << '\n';
    else
      std::cout << "Not available, the list is being modified\n";

    const std::string backtrace = Backtrace::make_backtrace();
    std::cout << log_time_str() << ANSI_BOLD_ON << ANSI_FG_RED
              << " Backtrace at the time of throwing std::bad_alloc" << ANSI_BOLD_OFF
              << ANSI_FG_DEFAULT << '\n';
    std::cout << backtrace << '\n';
  }
  catch (...)
  {
    std::cerr << "Failed to log the out of memory error\n";
  }

  throw std::bad_alloc();
}

[[noreturn]] void terminate_new_handler()
try
{
  // Throw std::bad_alloc to have it in exception trace for terminate handler
  throw std::bad_alloc();
}
catch (...)
{
  // std::terminate handler will handle loggin - no need to log anything here
  std::terminate();
}

void set_new_handler(const std::string& name)
{
  if (name == "default")  // system default may change in C++20
    std::set_new_handler(&bad_alloc_new_handler);
  else if (name == "bad_alloc")
    std::set_new_handler(&bad_alloc_new_handler);
  else if (name == "terminate")
    std::set_new_handler(&terminate_new_handler);
  else
    throw Fmi::Exception(BCP, "Unknown new_handler").addParameter("name", name);
}

// Block signals before starting new threads and set the signal handlers
void init_signals()
{
  // Block signals before starting new threads

  block_signals();

  // Set special SIGTERM, SIGBUS and SIGWINCH handlers

  struct sigaction action;             // NOLINT(cppcoreguidelines-pro-type-member-init)
  action.sa_handler = signal_handler;  // NOLINT(cppcoreguidelines-pro-type-union-access)
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  sigaction(SIGBUS, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  sigaction(SIGWINCH, &action, nullptr);

  // We also want to record other common non-core dumping signals
  sigaction(SIGHUP, &action, nullptr);
  sigaction(SIGINT, &action, nullptr);

  struct sigaction action2;                   // NOLINT(cppcoreguidelines-pro-type-member-init)
  action2.sa_handler = crash_signal_handler;  // NOLINT(cppcoreguidelines-pro-type-union-access)
  sigemptyset(&action2.sa_mask);
  action2.sa_flags = 0;
  sigaction(SIGSEGV, &action2, nullptr);
}

// The number of server threads
unsigned get_server_threads(SmartMet::Spine::Options& options)
{
  unsigned server_threads = SmartMet::Server::AsyncServer::DEFAULT_ASYNC_THREAD_SIZE;
  if (options.itsConfig.exists("server_threads"))
  {
    options.itsConfig.lookupValue("server_threads", server_threads);
    if (server_threads < 1)
      server_threads = SmartMet::Server::AsyncServer::DEFAULT_ASYNC_THREAD_SIZE;
  }
  return server_threads;
}

// Stop the tasks and the server
void stop_server()
{
  tasks->stop();
  server->shutdownServer();
  tasks->wait();
}

// Abort if the server does not shut down in time after SIGINT, or if more signals arrive
void sigint_watchdog(double& sigint_cnt)
{
  for (int i = 0; i < 1200; i++)
  {
    boost::this_thread::sleep_for(boost::chrono::milliseconds(50));
    if (last_signal == SIGINT || last_signal == SIGTERM)
    {
      last_signal = 0;
      sigint_cnt++;
      if (sigint_cnt > 5)
      {
        std::cout << "*** Too many SIGINT or SIGTERM signals after first SIGINT. "
                     "Committing suicide\n";
        abort();
      }
    }
    else
    {
      sigint_cnt = std::max(0.0, sigint_cnt - 0.05);
    }
  }
  std::cout << "*** Timed out waiting for server to shut down after SIGINT\n";
  abort();
}

// Handle a received signal. Returns the exit code if the server is to exit.
std::optional<int> handle_signal(int sig, double& sigint_cnt)
{
  std::cout << "\n"
            // NOLINTNEXTLINE(concurrency-mt-unsafe): only used when the server is about to terminate on a fatal signal
            << ANSI_BG_RED << ANSI_BOLD_ON << ANSI_FG_WHITE << "Signal '" << strsignal(sig)
            << "' (" << sig << ") received ";

  if (sig == SIGBUS || sig == SIGWINCH)
  {
    std::cout << " - ignoring it!" << ANSI_FG_DEFAULT << ANSI_BOLD_OFF << ANSI_BG_DEFAULT
              << '\n';
    last_signal = 0;
    return {};
  }
  if (sig == SIGTERM || sig == SIGHUP)
  {
    std::cout << " - shutting down!" << ANSI_FG_DEFAULT << ANSI_BOLD_OFF << ANSI_BG_DEFAULT
              << '\n';

    stop_server();

    // Save heap profile if it has been enabled
    // mallctl("prof.dump", nullptr, nullptr, nullptr, 0);
    return 0;
  }
  if (sig == SIGINT)
  {
    last_signal = 0;
    Fmi::AsyncTask shutdown_timer("Shutdown timer",
                                  [&sigint_cnt]() { sigint_watchdog(sigint_cnt); });
    std::cout << " - shutting down!" << ANSI_FG_DEFAULT << ANSI_BOLD_OFF << ANSI_BG_DEFAULT
              << '\n';

    stop_server();
    shutdown_timer.cancel();

    // Save heap profile if it has been enabled
    // mallctl("prof.dump", nullptr, nullptr, nullptr, 0);
    return 0;
  }

  // Not expected: only the signals above are handled. Still stop the
  // server and the Reactor properly instead of leaving main() with
  // everything running.
  std::cout << " - exiting!" << ANSI_FG_DEFAULT << ANSI_BOLD_OFF << ANSI_BG_DEFAULT << '\n';

  stop_server();
  return 1;
}

}  // anonymous namespace

int main(int argc, char* argv[])
{
  try
  {
    // Ensure that the registered static object cleanup is done before the exit
    Fmi::StaticCleanup::AtExit cleanup;

    Fmi::gdalRegisterAll();

    // Parse options

    SmartMet::Spine::Options options;
    if (!options.parse(argc, argv))
      exit(1);  // NOLINT - no threads yet

    // Use the system locale or autocomplete may not work properly (iconv requirement)
    static_cast<void>(std::setlocale(LC_ALL, ""));  // NOLINT - no threads yet

    // Numbers are always read and written with a decimal point. This must be
    // set here before any threads start: setlocale() changes the whole process,
    // and engines initialized in parallel must not change it.
    static_cast<void>(std::setlocale(LC_NUMERIC, "C"));  // NOLINT - no threads yet

    // Set new_handler
    set_new_handler(options.new_handler);

    std::unique_ptr<backward::SignalHandling> sh;
    if (options.stacktrace)
      sh.reset(new backward::SignalHandling(core_signals));

    reactor.reset(new SmartMet::Spine::Reactor(options));

    //
    // Default handler for shutdown timeout is to abort the process.
    // We do not however want to cause coredump in this case.
    //
    reactor->onShutdownTimedOut([]() -> void { kill(getpid(), SIGKILL); });

    unsigned server_threads = get_server_threads(options);

    server.reset(new SmartMet::Server::AsyncServer(options, *reactor, server_threads));

    tasks.reset(new Fmi::AsyncTaskGroup);

    tasks->on_task_error(
        [](const std::string& /* dummy*/)
        {
          if (server)
            server->shutdownServer();
          else
            throw;
        });

    tasks->stop_on_error(true);

    tasks->add("ini-reactor",
               []()
               {
                 init_signals();
                 reactor->init();
               });

    tasks->add("srv-run",
               []()
               {
                 init_signals();
                 std::this_thread::sleep_for(std::chrono::seconds(3));
                 std::cout << ANSI_BG_GREEN << ANSI_BOLD_ON << ANSI_FG_WHITE
                           << "Launched Synapse server" << ANSI_FG_DEFAULT << ANSI_BOLD_OFF
                           << ANSI_BG_DEFAULT << '\n'
                           << std::flush;
                 server->run();
               });

    // Sleep until a signal comes, and then either handle it or exit

    double sigint_cnt = 0;

    while (true)
    {
      // Wake even when another thread receives the signal. Keep the periodic
      // task check as a fallback if eventfd creation failed.
      pollfd wake{signal_fd, POLLIN, 0};
      if (::poll(&wake, 1, 1000) > 0 && (wake.revents & POLLIN))
      {
        std::uint64_t count;
        const auto drained = ::read(signal_fd, &count, sizeof(count));
        (void)drained;
      }
      tasks->handle_finished();
      // FIXME: handle case when all tasks have ended

      std::cout << std::flush;

      int sig = last_signal;

      if (SmartMet::Spine::Reactor::isShutdownFinished())
      {
        stop_server();
        return 0;
      }

      if (sig != 0)
      {
        auto exitcode = handle_signal(sig, sigint_cnt);
        if (exitcode)
          return *exitcode;
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.printError();

    return -1;
  }
}
