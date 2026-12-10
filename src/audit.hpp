// Handoff audit: bench replay, evidence ledger, interval net accounting and pan
// geometry for the two-crate transfer fixture in this repository.
//
// devices/bench.elf is treated as a read-only instrument. The tool reproduces
// its observable contract and recovers the per-record calibration that the
// printed ticket deliberately hides. Every number in the report is recomputed
// from the frozen input tables plus the two transcriptions.
#ifndef HANDOFF_AUDIT_HPP
#define HANDOFF_AUDIT_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace handoff {

constexpr double kEps = 1e-9;

// ---------------------------------------------------------------------------
// Closed interval with outward-safe comparisons.
// ---------------------------------------------------------------------------
struct Range {
    double lo = 0.0;
    double hi = 0.0;

    bool empty() const { return lo > hi + kEps; }
    bool contains(double v) const { return v >= lo - kEps && v <= hi + kEps; }
    Range expand(double d) const { return {lo - d, hi + d}; }
    Range intersect(const Range& o) const { return {lo > o.lo ? lo : o.lo, hi < o.hi ? hi : o.hi}; }
    Range hull(const Range& o) const { return {lo < o.lo ? lo : o.lo, hi > o.hi ? hi : o.hi}; }
    static Range point(double v) { return {v, v}; }
};

// ---------------------------------------------------------------------------
// Frozen input tables.
// ---------------------------------------------------------------------------
struct LoadRecord {
    std::string crate;
    double window_from = 0;
    double window_until = 0;
    std::vector<int> receiver_options;
    int issued_tare_ref = 0;
    double max_uncertainty = 0;
    double latest = 0;
};

struct TareRow {
    int ref = 0;
    int receiver = 0;
    double from = 0;
    double to = 0;
    double uncertainty = 0;
};

struct BenchWindow {
    std::string mode;
    double earliest = 0;
    double duration = 0;
    double available_until = 0;
    int crates_per_slot = 0;
};

struct PanCell {
    std::string fixture;  // "lower" (big scale) / "handoff" (transfer scale)
    int cell = 0;
    double x = 0;
    double y = 0;
    double force_error = 0;
    double low_support = 0;
    double high_support = 0;
};

struct MotionRow {
    std::string crate;  // label on the sheet; not trusted for identity
    int sample = 0;
    double from = 0;
    double to = 0;
    double x_lo = 0, x_hi = 0;
    double y_lo = 0, y_hi = 0;
};

struct Reservation {
    std::string crate;
    std::string order;
    double before = 0;
    double after = 0;
    double required_net = 0;
    double max_unsettled = 0;
};

struct BenchRecord {
    int contact = 0;
    double elapsed = 0;
    double reading = 0;
    double steady = 0;
};

struct BenchCase {
    std::string key;    // "west" / "east"
    std::string path;
    std::string label;  // header identifier
    std::size_t declared = 0;
    std::vector<BenchRecord> records;
    bool parsed = false;
    std::string parse_error;

    bool model_valid = false;
    int model_exit = 2;
    std::string model_stdout;

    bool observed = false;  // real ELF executed
    int observed_exit = -1;
    std::string observed_stdout;
};

struct Fixtures {
    std::vector<LoadRecord> loads;
    std::vector<TareRow> tares;
    std::vector<BenchWindow> windows;
    std::vector<PanCell> pan;
    std::vector<MotionRow> motions;
    std::vector<Reservation> reservations;
    std::map<std::string, BenchCase> cases;  // keyed "west"/"east"

    const LoadRecord* load(const std::string& crate) const;
    const Reservation* reservation(const std::string& crate) const;
    const BenchWindow* window(const std::string& mode) const;
    const PanCell* cell(const std::string& fixture, int cell) const;
};

Fixtures load_fixtures(const std::string& root, const std::string& west_case,
                       const std::string& east_case);

// ---------------------------------------------------------------------------
// Instrument model (reconstructed from devices/bench.elf).
// ---------------------------------------------------------------------------
// Observable contract (verified byte-for-byte against the ELF):
//   header "<name> <count>", name in {west,east}, 1 <= count <= 10000;
//   exactly count records: contact 0..3, elapsed finite >= 0, reading finite in
//   [0,250], steady finite with |steady| <= 1; any violation -> empty stdout and
//   exit 2. Otherwise stdout is fixed with one decimal:
//       ticket gross=<gross> tare=30.0 net=<gross-30> stable=yes   (exit 0)
//   where gross is the plain mean of the readings.
//
// Hidden calibration recovered from the binary (never printed):
//   each record is given tare 30 + 0.4*steady, except that on the east
//   transmitter records 4, 5 and 8 carry a flat 2.3 kg previous-pad offset
//   instead (the two terms are exclusive, not additive).
struct Device {
    static constexpr double kTicketTare = 30.0;
    static constexpr double kSteadyScale = 0.4;
    static constexpr double kPadOffset = 2.3;
    static constexpr int kMaxRecords = 10000;

    static bool validates(const BenchRecord& r);
    static bool previous_pad_pressing(const std::string& label, std::size_t index);
    static double hidden_tare(const std::string& label, std::size_t index, const BenchRecord& r);
    static double hidden_payload(const std::string& label, std::size_t index, const BenchRecord& r);

    struct Replay {
        bool valid = false;
        int exit_code = 2;
        double gross = 0;
        double net = 0;
        std::string stdout_text;
    };
    static Replay replay(const std::string& label, const std::vector<BenchRecord>& records);
};

bool parse_transcript(const std::string& text, BenchCase* out, std::string* error);

// Runs the real ELF on a transcript. Returns false if it cannot be executed.
bool run_bench_elf(const std::string& elf_path, const std::string& case_path,
                   int* exit_code, std::string* stdout_text);

// ---------------------------------------------------------------------------
// Merged observations.
// ---------------------------------------------------------------------------
struct Sample {
    int index = 0;
    int contact = 0;
    double elapsed = 0;
    int face = 0;      // 0 lower, 1 handoff
    int cell = 0;
    int receiver = 0;  // contact % 2

    double payload_west = 0;   // reading - (30 + 0.4*steady)
    double payload_east = 0;   // reading - hidden east tare
    bool stale_east = false;   // east take still carried the previous pad
    bool present = false;      // both transcripts carry this sample
    bool consistent = false;   // fresh west and corrected east agree
    double disagreement = 0;
    double force_error = 0;
};

std::vector<Sample> merge(const Fixtures& fx, std::vector<std::string>* diagnostics);

struct Occurrence {
    int id = 0;
    int face = 0;
    double from = 0;
    double to = 0;
    std::vector<int> samples;
    double center = 0;     // mean fresh payload of the two cells
    double uncertainty = 0;
    Range payload;         // center +- uncertainty
    // Raw per-cell platform loads (fresh, west channel) for the geometry pass.
    double cell_force[2] = {0, 0};
    bool has_stale = false;
    double stale_center = 0;
    Range stale_payload;   // low take visible while the old pad still pressed
    std::vector<std::string> owners;  // crates present and tare-qualified

    bool contested() const { return owners.size() >= 2; }
};

std::vector<Occurrence> build_occurrences(const Fixtures& fx, const std::vector<Sample>& samples);

// ---------------------------------------------------------------------------
// Tare qualification and ledger.
// ---------------------------------------------------------------------------
struct TareQual {
    bool usable = false;
    int ref = 0;
    int receiver = 0;
    double uncertainty = 0;
    Range valid_at;
};

TareQual qualify_tare(const Fixtures& fx, const std::string& crate, int receiver, double t);

struct CrateLedger {
    std::string crate;
    int issued_ref = 0;
    Range window;
    Range voucher;  // required +- max_unsettled
    double required_net = 0;
    double max_unsettled = 0;
    double latest = 0;
    double before = 0;
    double after = 0;
    std::set<int> receivers;
    std::vector<int> exclusive;
    std::vector<int> contested;
    std::vector<int> unqualified;
};

std::map<std::string, CrateLedger> build_ledgers(const Fixtures& fx,
                                                 const std::vector<Occurrence>& occ);

// ---------------------------------------------------------------------------
// Net accounting.
// ---------------------------------------------------------------------------
struct WeightModel {
    bool has_evidence = false;
    std::size_t observations = 0;
    double center = 0;
    double uncertainty = 0;
    Range strict;      // fresh observations only
    Range optimistic;  // a stale low take may stand for this crate
    std::vector<int> credited_occurrences;
};

// `owners` maps occurrence id -> crate name ("" = not attributed to anyone).
WeightModel weigh(const std::vector<Occurrence>& occ,
                  const std::map<int, std::string>& owners, const std::string& crate,
                  bool allow_stale);

struct Assignment {
    std::map<int, std::string> owners;
    std::map<std::string, WeightModel> strict;
    std::map<std::string, WeightModel> optimistic;
    std::map<std::string, bool> fits_strict;
    std::map<std::string, bool> fits_optimistic;
};

struct AssignmentSpace {
    std::vector<Assignment> assignments;
    std::size_t contested_occurrences = 0;
    bool truncated = false;

    std::map<std::string, Range> strict_hull;
    std::map<std::string, Range> optimistic_hull;
    std::map<std::string, bool> any_strict;
    std::map<std::string, bool> any_optimistic;
    std::map<std::string, bool> all_strict;
    std::map<std::string, bool> all_optimistic;

    // Partitions under which the named crate reconciles, and those under which
    // every crate reconciles.
    std::map<std::string, std::vector<std::size_t>> fitting;
    std::vector<std::size_t> joint_strict;
    std::vector<std::size_t> joint_optimistic;
};

// Which single contested occurrence, if reassigned, flips the joint verdict:
// when some partitions let every crate reconcile optimistically but none do
// strictly, this names the occurrence whose assignment separates the crates.
struct SeparatingChoice {
    bool found = false;
    int occurrence = -1;
    std::string from_crate;   // owner in the optimistic partition
    std::string to_crate;     // owner in the incompatible partition
    std::string note;
};

SeparatingChoice find_separating_choice(const AssignmentSpace& space);

AssignmentSpace enumerate(const std::vector<Occurrence>& occ,
                          const std::map<std::string, CrateLedger>& ledgers,
                          std::size_t cap = 1u << 16);

// ---------------------------------------------------------------------------
// Pan geometry.
// ---------------------------------------------------------------------------
struct FrameFit {
    // x_handoff -> x_lower:  x_lower = scale * x_handoff + offset
    double scale = 1.0;
    double offset = 0.0;
    double dy = 0.0;
    double residual = 0.0;
    bool valid = false;
};

struct MomentBand {
    int occurrence = 0;
    int face = 0;
    double x_face = 0;    // centre of force in the face's own frame
    double x_common = 0;  // same centre mapped to the common (lower) frame
    Range band;           // x_common +- force-derived tolerance
    double total = 0;
    bool degenerate = false;  // force split too close to symmetric to locate
};

struct PositionRow {
    int occurrence = 0;
    double from = 0, to = 0;
    std::string label;
    bool time_overlap = false;
    double x_lo = 0, x_hi = 0;
    bool contains_band = false;
};

struct GeometryReport {
    FrameFit fit;
    std::vector<MomentBand> bands;
    std::vector<PositionRow> rows;
    // Per contested occurrence: how many distinct motion labels cover the band.
    std::map<int, std::vector<std::string>> compatible_labels;
    bool separates_crates = false;
    std::size_t matching_rows = 0;
    std::size_t contested_occurrences = 0;
    std::size_t ambiguous_occurrences = 0;  // >=2 labels or 0 labels compatible
    std::string verdict;
    std::string separating_contact;
    std::string separating_setting;
};

GeometryReport analyse_geometry(const Fixtures& fx, const std::vector<Sample>& samples,
                                const std::vector<Occurrence>& occ);

// ---------------------------------------------------------------------------
// Dispositions.
// ---------------------------------------------------------------------------
struct Disposition {
    std::string mode;
    double start = 0;
    double finish = 0;
    double available_until = 0;
    int crates_per_slot = 0;
    bool feasible = false;

    std::vector<std::string> retained;
    std::vector<std::string> reweighed;
    std::map<std::string, Range> net;
    std::map<std::string, double> release;
    std::map<std::string, bool> on_time;

    int transferable_now = 0;    // can be handed over with evidence already in hand
    int transferable_after = 0;  // becomes transferable once the slot completes
    int transferable_total = 0;
    double earliest_release = 0;

    std::map<std::string, std::vector<int>> retained_scope;
    bool double_settles = false;
    std::vector<std::string> notes;
};

struct DispositionPair {
    Disposition partial;
    Disposition separate;
    std::string recommendation;
    std::string rationale;
};

DispositionPair plan_dispositions(const Fixtures& fx,
                                  const std::map<std::string, CrateLedger>& ledgers,
                                  const AssignmentSpace& space);

// ---------------------------------------------------------------------------
// Timelines and output.
// ---------------------------------------------------------------------------
struct Timeline {
    std::string crate;
    double first = 0;
    double last = 0;
    std::size_t samples = 0;
    std::size_t occurrences = 0;
    bool complete = false;
    std::vector<std::string> gaps;
};

std::map<std::string, Timeline> build_timelines(const Fixtures& fx,
                                                const std::vector<Sample>& samples,
                                                const std::vector<Occurrence>& occ);

struct Report {
    Fixtures fx;
    std::vector<std::string> diagnostics;
    std::vector<Sample> samples;
    std::vector<Occurrence> occurrences;
    std::map<std::string, CrateLedger> ledgers;
    AssignmentSpace space;
    GeometryReport geometry;
    SeparatingChoice separating;
    DispositionPair plan;
    std::map<std::string, Timeline> timelines;

    // Mass bookkeeping: the three ways the same physical weight can be counted
    // more than once, each quantified separately.
    double net_once = 0;          // sum of one net per occurrence (correct)
    double cell_double = 0;       // duplicate mass from counting both cells
    double channel_double = 0;    // duplicate mass from counting west+east
    double repeat_double = 0;     // duplicate mass from summing repeated weighings
    double pad_double = 0;        // duplicate mass from crediting the stale pad
    std::size_t occurrence_count = 0;
};

Report build_report(const Fixtures& fx, bool probe_device, const std::string& root,
                    int drop_sample = -1);

std::string to_json(const Report& r);
std::string to_text(const Report& r);
std::string to_explain(const Report& r);
std::string fingerprint(const Report& r);

std::string num(double v, int digits = 6);

}  // namespace handoff

#endif
