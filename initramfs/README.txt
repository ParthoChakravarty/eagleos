EagleOS v0.6.0 — Unix Process & Terminal Model
==============================================
Key features active right now:
  • PID 1 /bin/init supervising Ring 3 /bin/sh
  • fork() with Copy-on-Write (CoW) paging + execve()
  • pipe() IPC, brk()/malloc(), anonymous mmap()/munmap()
  • FPU/SSE context switching (FXSAVE/FXRSTOR)
  • POSIX signals (SIGINT via Ctrl+C, SIGTERM, SIGKILL, SIGPIPE)
  • Full-screen dark-slate UTF-8 anti-aliased ANSI terminal
  • Shell operators: ; && || | > >> < and quoted arguments

Try:
  forktest
  ls /bin | wc -l
  cat /etc/os-release | grep -n Eagle
  echo "Hello EagleOS → UTF-8 ✓" > /tmp_msg.txt && cat /tmp_msg.txt && rm /tmp_msg.txt
