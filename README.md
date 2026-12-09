# Chlorine - Switch 2 Crash Reporter

Chlorine is a kaiHEN-based replacement for `creport` to obtain the full crash report for games unencrypted, most importantly: with a trace. 

> [!CAUTION]
> 
> This program takes over a system module in its entirety and uses that to write to your error log. If your console goes online again, this leaves a noticeable trace that could easily ban your console from online. Do not use this unless you're developing homebrew or game mods and know what you're doing, and are willing to accept the risks. 


## How does it work?

Chlorine mounts a new module above `creport`'s `main` module by patching in an `rtld`, and then intercepts the arguments the original `main` would use to generate an encrypted crash report and uses them to attach to the crashing game, read all the necessary details, save it, and cleanly close the game. This stops before `main`, so Nintendo's original `creport` is entirely replaced.

`creport` doesn't have the permissions to write to anything or call nearly any other service handles, so instead it passes the report on to `erpt` to add an error to the console's error history (hence the ban risk) with an attached txt file with the full crash report.

The Chlorine homebrew app then presents this error report for partial viewing on the console, but can place the full report onto your SD card at `sdmc:/chlorine/YYYY-MM-DD HH-MM-SS <Game Name/Program ID>.txt` (and sometimes `.jpg`). Chlorine will show more than the error log in settings on the console, since occasionally the system asks for errors to be hidden.

kaiHEN blocks LayeredFS to programs that are not games, Chlorine, unfortunately, depends on a modified version of kaiHEN that skips that check. I have a fork with files available to download based on the `28e3044` commit. If upstream kaiHEN loses or loosens this check, I'll remove this notice and you can go back to main. Regardless, I will update my fork when new versions of kaiHEN come out.

This obviously doesn't catch crashes that aren't caught by `creport`, but most crashes while developing homebrew and mods should go in that direction (including some fatals), and this will save you an incredible amount of time. It can catch games and system programs/applets.


## Installation

Since this requires a modified version of kaiHEN, you will need to restart your console and re-acquire using whatever method you prefer, but with the kaiHEN files to be staged replaced with [this release from my fork](https://github.com/Ben216k/kaihen/releases/tag/20261207.chlorine). This version includes hot updating for kaiHEN, what upstream will have soon, so if you avoid crashing your console, you don't need to reboot after this one!

Download the [latest release](https://github.com/Ben216k/Chlorine/releases/latest) and extract it to the root of your SD card. That would add these two files:

- `sdmc:/kaihen/contents/0400000000000036/exefs/rtld` 
- `sdmc:/switch/chlorine.nro`

The next time you have a crash, you can get the report from Chlorine, and solve your problem immediately. This installation is really simple, beyond the modified kaiHEN. 

If you need to update Chlorine, download the latest release and replace those two files, and then you're done.

To uninstall, delete those two files.

Building from source: have devkitPro with [ounce-devkit](https://github.com/ouncebrew/ounce-devkit) and `switch-zlib`, then run `make`. Output will be in `./build/sd`.


## Every detail featured in the log

- Chlorine's version
- The original arguments passed to `creport` by the system (containing the crashed game's PID)
- Chlorine's attempt to attach (`attach 00000000` is a success) and the debug events provided by the kernel.
    - `type 0` details about the process
    - `type 4` the faulting thread and its named exception
    - `type 4` the event caused by the debugger attaching
- The modules of the program with build IDs, names, and their offset ranges (when available)
- The error code, the exception's details, dying message when available
- Tons of details about the faulting thread:
    - The kernel ID, thread name, and the thread's registers
    - The frame pointer `fp`, the stack pointer `sp`, `psr` condition flags
    - The faulting instruction `pc`, the return address `lr` from the most recent `bl`
    - The backtrace from `fp` (up to 48 frames)
    - Demangled function names where available
    - The raw instructions at and around `pc` and `lr`
    - The stack 0x400 bytes upward from `sp`
    - The data memory at the registers from 0x20 before to 0x60 after
    - The thread's IPC buffer
- Brief details about other threads (name, `pc`, `lr`, a backtrace, the `svc` if they're waiting on the kernel)
- A memory map with address, size, type, attributes, and permissions for each region.
- The debugger, program, and Chlorine closing
- A screenshot if the console asks for one

An example report can be found [here](extras/unallowedcall-example.txt).

If this is not everything you need, please tell me in an issue and I'll look to implement it! 

## License

Chlorine is licensed under GNU General Public License, version 2 only (GPL-2.0-only, [LICENSE](LICENSE)), with the exemption below.

Exemptions:
- [Nintendo](https://github.com/Nintendo) is exempt from GPLv2 licensing and may (at its option) instead license any source code authored for Chlorine under the Zero-Clause BSD license.


## Credits

- kurumuz for kaiHEN
- Chlorine was developed with assistance from Anthropic's Claude Opus 5.5 during research, implementation, and debugging. Design/architectural/user-facing decisions and this document were entirely made by me.

![Chlorine Homebrew app preview](extras/chlorine-app.jpg)