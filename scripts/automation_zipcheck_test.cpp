// Host test of AutomationZipCheck.hpp (creality-mcp open item #11). No wx, no boost.
// Build and run on a Linux or Windows host:
//
//   g++ -std=c++17 -I src -I src/miniz scripts/automation_zipcheck_test.cpp src/miniz/miniz.c -o zipcheck
//   ./zipcheck <file.3mf> ...            prints "ok <file>" or "refused <file>: <why>"
//   ./zipcheck --expect ok|refused <file.3mf> ...   exit 1 when a result differs
#include "slic3r/GUI/AutomationZipCheck.hpp"

#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char** argv)
{
    std::string expect;
    int         first = 1;
    if (argc > 2 && std::strcmp(argv[1], "--expect") == 0) {
        expect = argv[2];
        first  = 3;
    }
    int wrong = 0;
    for (int i = first; i < argc; ++i) {
        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        std::string why;
        bool        safe = false;
        if (!mz_zip_reader_init_file(&zip, argv[i], 0))
            why = "The 3MF cannot be opened.";
        else {
            safe = Slic3r::GUI::zipcheck::configs_safe(zip, why);
            mz_zip_reader_end(&zip);
        }
        const std::string got = safe ? "ok" : "refused";
        std::printf("%s %s%s%s\n", got.c_str(), argv[i], safe ? "" : ": ", why.c_str());
        if (!expect.empty() && got != expect)
            ++wrong;
    }
    if (!expect.empty())
        std::printf("%d of %d differ from %s\n", wrong, argc - first, expect.c_str());
    return wrong == 0 ? 0 : 1;
}
