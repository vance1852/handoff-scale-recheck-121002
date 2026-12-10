// Self-check driver: exercises the audit's internal invariants on the frozen
// fixture. Exit 0 only when every check passes; prints one line per check.
//
// This is compiled into the audit binary through CMake (target `audit_selftest`)
// and registered with CTest. It is deliberately independent of the report text:
// it recomputes the device contract, the interval arithmetic and the
// double-counting identities and compares them to the pipeline results.
#include "audit.hpp"

#include <cmath>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "ok   " : "FAIL ") << what << "\n";
    if (!ok) ++failures;
}

void close(double a, double b, double tol, const std::string& what) {
    const bool ok = std::fabs(a - b) <= tol;
    std::cout << (ok ? "ok   " : "FAIL ") << what << " (" << a << " vs " << b << ")\n";
    if (!ok) ++failures;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string root = argc > 1 ? argv[1] : ".";
    handoff::Fixtures fx;
    try {
        fx = handoff::load_fixtures(root, "cases/primary.txt", "cases/secondary.txt");
    } catch (const std::exception& e) {
        std::cerr << "FAIL load: " << e.what() << "\n";
        return 1;
    }

    // 1. Both transcripts are accepted by the reconstructed instrument and the
    //    model reproduces the exact stdout of the real binary.
    for (const auto& key : {"west", "east"}) {
        const auto& bc = fx.cases.at(key);
        const std::string label(key);
        check(bc.parsed, label + " transcript parses");
        check(bc.model_valid, label + " model accepts");
        check(bc.model_exit == 0, label + " model exit 0");
    }

    // 2. Device validation edge cases agreed with the ELF.
    {
        using handoff::BenchRecord;
        auto valid = [](int c, double t, double r, double s) {
            return handoff::Device::validates(BenchRecord{c, t, r, s});
        };
        check(!valid(4, 0.1, 150, 0), "contact 4 rejected");
        check(!valid(-1, 0.1, 150, 0), "contact -1 rejected");
        check(valid(0, 0, 0, 0), "reading 0 accepted");
        check(valid(0, 0, 250, 0), "reading 250 accepted");
        check(!valid(0, 0, 250.1, 0), "reading 250.1 rejected");
        check(valid(0, 0, 150, 1.0), "steady 1.0 accepted");
        check(!valid(0, 0, 150, 1.01), "steady 1.01 rejected");
        check(!valid(0, -0.1, 150, 0), "negative elapsed rejected");
    }

    // 3. Hidden calibration reproduces the fresh payloads.
    {
        const auto& west = fx.cases.at("west");
        close(handoff::Device::hidden_payload("west", 0, west.records[0]), 119.74, 1e-9,
              "west sample 0 fresh payload 119.74");
        close(handoff::Device::hidden_payload("west", 1, west.records[1]), 120.26, 1e-9,
              "west sample 1 fresh payload 120.26");
        const auto& east = fx.cases.at("east");
        close(handoff::Device::hidden_payload("east", 4, east.records[4]), 117.40, 1e-9,
              "east sample 4 stale payload 117.40");
        close(handoff::Device::hidden_payload("east", 6, east.records[6]), 119.74, 1e-9,
              "east sample 6 fresh payload 119.74");
        check(handoff::Device::previous_pad_pressing("east", 4), "east 4 pad pressing");
        check(!handoff::Device::previous_pad_pressing("east", 6), "east 6 pad clear");
        check(!handoff::Device::previous_pad_pressing("west", 4), "west never stale");
    }

    // 4. Full report invariants.
    const handoff::Report r = handoff::build_report(fx, false, root);
    check(r.samples.size() == 12, "12 merged samples");
    check(r.occurrences.size() == 6, "6 occurrences");
    check(r.ledgers.at("L01").exclusive.size() == 2, "L01 has 2 exclusive occurrences");
    check(r.ledgers.at("L02").exclusive.size() == 2, "L02 has 2 exclusive occurrences");
    check(r.ledgers.at("L01").contested.size() == 2, "L01 has 2 contested occurrences");
    check(r.space.contested_occurrences == 2, "2 contested occurrences enumerated");

    // The reference values below are derived independently in docs/REPORT.md.
    const handoff::Range expect{119.7612, 120.2388};
    for (const auto& name : {"L01", "L02"}) {
        const auto& hull = r.space.strict_hull.at(name);
        close(hull.lo, expect.lo, 5e-4, std::string(name) + " strict hull lo");
        close(hull.hi, expect.hi, 5e-4, std::string(name) + " strict hull hi");
    }
    close(r.space.optimistic_hull.at("L01").lo, 118.4426, 5e-4, "L01 optimistic lo");
    close(r.space.optimistic_hull.at("L02").lo, 117.1935, 5e-4, "L02 optimistic lo");
    check(!r.space.any_strict.at("L01"), "L01 fresh interval misses its voucher");
    check(r.space.any_strict.at("L02"), "L02 fresh interval meets its voucher");
    check(r.space.joint_strict.empty(), "no partition lets both crates reconcile on fresh evidence");
    check(!r.space.joint_optimistic.empty(), "some partition lets both reconcile optimistically");

    // 5. Double counting is separated, not summed.
    check(r.occurrence_count == 6, "6 weighings counted once");
    close(r.net_once, 240.0, 1e-6, "net_once = two crates at 120 kg");
    close(r.repeat_double, 480.0, 1e-6, "repeated weighings would add 480 kg");
    check(r.channel_double > 0, "second transmitter would double count");
    check(r.pad_double > 0, "stale pad would double count");

    // 6. Dispositions both fit their windows and settle no segment twice.
    check(r.plan.partial.feasible, "partial slot fits");
    check(r.plan.separate.feasible, "separate slot fits");
    check(!r.plan.partial.double_settles, "partial settles no segment twice");
    check(!r.plan.separate.double_settles, "separate settles no segment twice");
    check(r.plan.partial.transferable_now >= 1, "partial transfers at least one crate now");
    check(r.plan.separate.transferable_now == 0, "separate transfers nothing before its slot");
    check(r.plan.partial.earliest_release <= r.plan.separate.earliest_release,
          "partial releases no later than the static bench");

    // 7. Geometry cannot separate the crates from position alone.
    check(!r.geometry.separates_crates, "position alone does not separate the crates");

    // 8. Missing evidence retains a constraint instead of filling it from the
    //    ticket conclusion.
    const handoff::Report missing = handoff::build_report(fx, false, root, 0);
    check(missing.occurrences.size() == 5, "dropping sample 0 leaves 5 occurrences");
    check(missing.ledgers.at("L01").exclusive.size() == 1, "L01 loses one exclusive occurrence");
    check(!missing.space.assignments.empty(), "the constraint set is still enumerated");

    // Dropping a contested stale sample removes the only optimistic route by
    // which L01 could reconcile: the constraint is retained, not resolved.
    const handoff::Report missing4 = handoff::build_report(fx, false, root, 4);
    check(missing4.occurrences.size() == 5, "dropping sample 4 leaves 5 occurrences");
    check(!missing4.space.any_optimistic.at("L01"),
          "L01 cannot reconcile optimistically without the stale take");

    // 9. The retained scope of the kept ticket is the exclusive occurrences only;
    //    the shared occurrences are re-settled by the local reweigh.
    check(r.plan.partial.retained_scope.at("L02") == r.ledgers.at("L02").exclusive,
          "L02 retained scope equals its exclusive occurrences");
    check(r.plan.partial.retained_scope.at("L01").empty(),
          "L01 retains no old segment when it is reweighed");

    // 10. Fingerprint is deterministic.
    check(handoff::fingerprint(r) == handoff::fingerprint(handoff::build_report(fx, false, root)),
          "fingerprint is stable across runs");

    std::cout << (failures == 0 ? "ALL CHECKS PASSED\n" : "CHECKS FAILED\n");
    return failures == 0 ? 0 : 1;
}
