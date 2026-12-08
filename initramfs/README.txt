EagleOS v0.5.0
==============
You are now running in Ring 3 (/bin/sh), spawned by /bin/init over SYSCALL/SYSRET.

Standalone Ring 3 ELF64 programs in /bin:
  /bin/init       First Ring 3 process (respawns /bin/sh on exit)
  /bin/sh         Interactive shell with cursor, arrows, history, Tab completion
  /bin/hello      Prints PID, argv, and AT_EXECFN from ELF auxv
  /bin/ls         Directory lister (-l, -a, -la)
  /bin/cat        File reader
  /bin/uname      System info (-a, -s, -n, -r, -m)
  /bin/faulttest  Ring 3 isolation test (null | div0 | kread | badptr)
