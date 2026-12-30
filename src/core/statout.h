/**
 * STATOUT.H - process-wide serialised stdout writer for STAT| and log lines
 *
 * Every STAT| emitter in one binary must share one mutex: the sender's main
 * loop, its stdin reader thread, the stitch controller (kvm.cpp /
 * kvm_x11_ctl.cpp) and the file-drop worker all write to the same stdout pipe,
 * and the GUI parses it line by line. Each writer therefore builds the whole
 * line first and passes it to mivaraStatWrite() (or mivaraStatErrWrite() for
 * stderr) in one call.
 *
 * The mutex lives in an inline function-local static (C++17): the standard
 * guarantees one instance across all translation units of a program, so no
 * separate source file or link dependency is needed. All writers in the same
 * process share it, including stderr (the GUI merges child stderr into the
 * stdout pipe).
 */
#ifndef MIVARA_STATOUT_H
#define MIVARA_STATOUT_H

#include <iostream>
#include <mutex>
#include <string>

/* One mutex per linked program (used by every STAT/log writer in it). */
inline std::mutex &mivaraStatMutex()
{
    static std::mutex m;
    return m;
}

/* Write one complete line/block (message must not end with a newline; one is
 * appended) atomically with respect to all other mivaraStatWrite() callers in
 * this process. Shared by STAT| records and human-readable log lines. */
inline void mivaraStatWrite(const std::string &message)
{
    std::string line = message;
    line.push_back('\n');
    std::lock_guard<std::mutex> lk(mivaraStatMutex());
    std::cout.write(line.data(), (std::streamsize)line.size());
    std::cout.flush();
}

/* Same for stderr lines: the GUI redirects child stderr to the stdout pipe,
 * so they must be serialised with STAT writes too. */
inline void mivaraStatErrWrite(const std::string &message)
{
    std::string line = message;
    line.push_back('\n');
    std::lock_guard<std::mutex> lk(mivaraStatMutex());
    std::cerr.write(line.data(), (std::streamsize)line.size());
    std::cerr.flush();
}

#endif /* MIVARA_STATOUT_H */
