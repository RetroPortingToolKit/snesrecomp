#include "content_helper.h"
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace snesrecomp {
namespace {
/* Shared with tools/content_progress.py. Keep only a bounded suffix so a
 * marker split across reads is still recognized. Other helper output stays
 * in its ordinary log; it does not become a UI status message. */
class ContentProgress {
 public:
  explicit ContentProgress(void (*started)(void)) : started_(started) {}
  void Poll(const fs::path& log) {
    if (!started_ || reported_) return;
    std::ifstream input(log, std::ios::binary);
    if (!input) return;
    input.seekg(position_);
    char data[4096];
    while (input.read(data, sizeof(data)) || input.gcount()) {
      const auto size = input.gcount();
      position_ += size;
      pending_.append(data, static_cast<size_t>(size));
      if (pending_.find(kStarted) != std::string::npos) {
        reported_ = true;
        started_();
        return;
      }
      if (pending_.size() > sizeof(kStarted) - 1)
        pending_.erase(0, pending_.size() - (sizeof(kStarted) - 1));
    }
  }
 private:
  static constexpr char kStarted[] = "[snes-content] work-started";
  void (*started_)(void);
  bool reported_ = false;
  std::streamoff position_ = 0;
  std::string pending_;
};
}
#ifdef _WIN32
static std::wstring Quote(const std::wstring& text) {
  std::wstring result=L"\""; unsigned slashes=0;
  for (wchar_t c : text) {
    if (c==L'\\') { ++slashes; continue; }
    result.append(c==L'"' ? slashes*2+1 : slashes,L'\\');
    result+=c; slashes=0;
  }
  result.append(slashes*2,L'\\'); return result+L"\"";
}
#endif
int RunContentHelper(const fs::path& exe, const std::vector<fs::path>& args,
                     const fs::path& cwd, const fs::path& log,
                     void (*work_started)(void)) {
  ContentProgress progress(work_started);
#if SNESRECOMP_SDL_CONSOLE
  throw std::runtime_error("External content tools are unavailable on this console.");
#elif defined(_WIN32)
  std::wstring command=Quote(exe.wstring());
  for (const auto& arg:args) command+=L" "+Quote(arg.wstring());
  SECURITY_ATTRIBUTES security{sizeof(security),nullptr,TRUE};
  HANDLE output=CreateFileW(log.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&security,
      CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
  if (output==INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create the content preparation log.");
  STARTUPINFOW startup{};startup.cb=sizeof(startup);startup.dwFlags=STARTF_USESTDHANDLES;
  startup.hStdOutput=output;startup.hStdError=output;
  PROCESS_INFORMATION process{};
  BOOL started=CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,TRUE,
      CREATE_NO_WINDOW,nullptr,cwd.c_str(),&startup,&process);
  CloseHandle(output);
  if (!started) throw std::runtime_error("Cannot start content preparation. Extract the complete download and try again.");
  CloseHandle(process.hThread);
  DWORD waited,code=1;
  if (!work_started) {
    waited=WaitForSingleObject(process.hProcess,INFINITE);
  } else {
    do {
      waited=WaitForSingleObject(process.hProcess,100);
      progress.Poll(log);
    } while (waited==WAIT_TIMEOUT); /* Poll interval, never a total-run cutoff. */
  }
  if (waited==WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess,&code);
  CloseHandle(process.hProcess);
  if (waited!=WAIT_OBJECT_0) throw std::runtime_error("Unable to wait for content preparation.");
  return static_cast<int>(code);
#else
  std::vector<std::string> storage{exe.string()};
  for (const auto& arg:args) storage.push_back(arg.string());
  std::vector<char*> argv;
  for (auto& value:storage) argv.push_back(value.data());
  argv.push_back(nullptr);
  std::string directory=cwd.string();
  int output=open(log.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644);
  if (output<0) throw std::runtime_error("Cannot create the content preparation log.");
  pid_t child=fork();
  if (child==0) {
    if (dup2(output,STDOUT_FILENO)<0 || dup2(output,STDERR_FILENO)<0 || chdir(directory.c_str())!=0) _exit(127);
    execv(argv[0],argv.data());_exit(127);
  }
  close(output);
  if (child<0) throw std::runtime_error("Cannot start content preparation.");
  int status=0;
  for (;;) {
    pid_t waited=waitpid(child,&status,work_started ? WNOHANG : 0);
    progress.Poll(log);
    if (waited==child) break;
    if (waited<0 && errno!=EINTR)
      throw std::runtime_error("Unable to wait for content preparation.");
    if (waited==0)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return WIFEXITED(status)?WEXITSTATUS(status):1;
#endif
}
}
