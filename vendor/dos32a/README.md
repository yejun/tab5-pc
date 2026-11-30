# DOS/32A

`dos32a.exe` is DOS/32A 9.1.2, unchanged, from https://github.com/amindlost/dos32a (`binw/dos32a.exe`, commit
06d8e3a). Its licence is `license.txt` here.

This product uses DOS/32 Advanced DOS Extender technology.

The firmware holds the file (`firmware/tab5_386/src/t386_dos32a_exe.h`, made by `tools/dos32a/gen.py`) and can put
it in memory in place of another extender's loader when a program starts (`t386_d32.h`).
