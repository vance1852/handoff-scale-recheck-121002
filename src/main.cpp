// Command-line entry point for the handoff audit.
//
// Exit codes:
//   0  report produced and every disposition reconciles
//   1  report produced; at least one crate cannot be reconciled under either
//      disposition (the audit's negative verdict)
//   2  invalid input / usage error
#include "audit.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void usage(std::ostream& os) {
    os << "usage: handoff_audit [options]\n"
          "  --root DIR        repository root (default: .)\n"
          "  --west FILE       west transcript (default: cases/primary.txt)\n"
          "  --east FILE       east transcript (default: cases/secondary.txt)\n"
          "  --probe           execute devices/bench.elf and compare its output\n"
          "  --missing N       remove sample N's evidence and show the retained constraint\n"
          "  --json            emit JSON (default)\n"
          "  --text            emit human-readable text\n"
          "  --explain         emit the reasoning summary\n"
          "  --fingerprint     emit only the stable digest\n"
          "  --help            this message\n"
          "\nexit codes: 0 all crates reconcile, 1 audited but unresolved, 2 usage/input error\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string root = ".";
    std::string west = "cases/primary.txt";
    std::string east = "cases/secondary.txt";
    bool probe = false;
    int drop_sample = -1;
    enum class Mode { Json, Text, Explain, Fingerprint } mode = Mode::Json;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need = [&](const char* name) -> std::string {
            if (i + 1 >= argc) throw std::runtime_error(std::string("missing value for ") + name);
            return argv[++i];
        };
        try {
            if (arg == "--root") root = need("--root");
            else if (arg == "--west") west = need("--west");
            else if (arg == "--east") east = need("--east");
            else if (arg == "--probe") probe = true;
            else if (arg == "--missing") {
                const std::string value = need("--missing");
                std::size_t used = 0;
                drop_sample = std::stoi(value, &used);
                if (used != value.size() || drop_sample < 0) throw std::runtime_error("bad --missing value");
            }
            else if (arg == "--json") mode = Mode::Json;
            else if (arg == "--text") mode = Mode::Text;
            else if (arg == "--explain") mode = Mode::Explain;
            else if (arg == "--fingerprint") mode = Mode::Fingerprint;
            else if (arg == "--help" || arg == "-h") { usage(std::cout); return 0; }
            else { usage(std::cerr); return 2; }
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 2;
        }
    }

    try {
        const handoff::Fixtures fx = handoff::load_fixtures(root, west, east);
        const handoff::Report report = handoff::build_report(fx, probe, root, drop_sample);

        switch (mode) {
            case Mode::Json: std::cout << handoff::to_json(report); break;
            case Mode::Text: std::cout << handoff::to_text(report); break;
            case Mode::Explain: std::cout << handoff::to_explain(report); break;
            case Mode::Fingerprint: std::cout << handoff::fingerprint(report) << "\n"; break;
        }

        // Verdict exit code: 0 when every crate reconciles with the evidence in
        // hand, 1 when at least one needs a reweigh. `--fingerprint` is a pure
        // digest dump and always returns 0 so it can be compared in shells.
        if (mode == Mode::Fingerprint) return 0;
        bool all_reconcile = true;
        for (const auto& [name, ok] : report.space.any_strict) {
            if (!ok) all_reconcile = false;
        }
        return all_reconcile ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 2;
    }
}
