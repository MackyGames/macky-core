// macky::steps: the lines a launcher reads, the one-at-a-time lock and the stop signal.
#include "macky/step_lines.hpp"

#include <unistd.h>

#include <cassert>
#include <csignal>
#include <iostream>

using namespace macky::steps;

int main() {
    assert(Quote("a\"b\\c\n\x01") == "\"a\\\"b\\\\c\\u000a\\u0001\"");
    assert(Quote("模拟 ñ 🎮") == "\"模拟 ñ 🎮\"");
    assert(Quote("x\xff\xc3") == "\"x\\ufffd\\ufffd\"");
    assert(Quote("\xed\xa0\x80") == "\"\\ufffd\\ufffd\\ufffd\"");  // a lone surrogate is not UTF-8
    assert(Object().Text("a", "b").Number("n", 7).Flag("f", true).List("l", {"x", "y"}).List("e", {}).Json() ==
           "{\"a\":\"b\",\"n\":7,\"f\":true,\"l\":[\"x\",\"y\"],\"e\":[]}");

    std::FILE* f = std::tmpfile();
    Writer w(f);
    w.Running("copy");
    w.Running("copy", 1, 2, "a/b");
    w.Failed("copy", "no_space");
    w.Cancelled("copy");
    w.Done("copy");
    std::rewind(f);
    std::string all;
    for (int c; (c = std::fgetc(f)) != EOF;) all += static_cast<char>(c);
    std::fclose(f);
    assert(all == "{\"step\":\"copy\",\"state\":\"running\"}\n"
                  "{\"step\":\"copy\",\"state\":\"running\",\"done\":1,\"total\":2,\"detail\":\"a/b\"}\n"
                  "{\"step\":\"copy\",\"state\":\"failed\",\"error\":\"no_space\"}\n"
                  "{\"step\":\"copy\",\"state\":\"cancelled\"}\n{\"step\":\"copy\",\"state\":\"done\"}\n");

    const std::string path = "/tmp/macky_step_lock_" + std::to_string(::getpid());
    {
        Lock one(path);
        assert(one.Held());
        assert(!Lock(path).Held());
    }
    assert(Lock(path).Held());
    ::unlink(path.c_str());
    assert(!Lock("/no/such/folder/lock").Held());

    InstallStopSignals();
    assert(!StopRequested());
    std::raise(SIGTERM);
    assert(StopRequested());
    std::cout << "step lines OK\n";
}
