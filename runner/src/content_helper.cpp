#include "content_helper.h"
#include <stdexcept>
#include <string>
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
                     const fs::path& cwd, const fs::path& log) {
#ifdef _WIN32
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
  DWORD waited=WaitForSingleObject(process.hProcess,INFINITE),code=1;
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
  while (waitpid(child,&status,0)<0) {
    if (errno!=EINTR) throw std::runtime_error("Unable to wait for content preparation.");
  }
  return WIFEXITED(status)?WEXITSTATUS(status):1;
#endif
}
}
