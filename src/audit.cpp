#include "audit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>

namespace handoff {
namespace {

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"') {
            if (quoted && i + 1 < s.size() && s[i + 1] == '"') { cur.push_back('"'); ++i; }
            else quoted = !quoted;
        } else if (c == ',' && !quoted) {
            out.push_back(cur);
            cur.clear();
        } else if (c != '\r') {
            cur.push_back(c);
        }
    }
    if (quoted) throw std::runtime_error("unterminated quoted CSV field");
    out.push_back(cur);
    return out;
}

double parse_double(const std::string& field, const std::string& where) {
    const std::string t = trim(field);
    if (t.empty()) throw std::runtime_error("empty numeric field in " + where);
    std::size_t used = 0;
    double value = 0;
    try { value = std::stod(t, &used); }
    catch (const std::exception&) { throw std::runtime_error("bad number '" + t + "' in " + where); }
    if (used != t.size() || !std::isfinite(value)) {
        throw std::runtime_error("bad number '" + t + "' in " + where);
    }
    return value;
}

int parse_int(const std::string& field, const std::string& where) {
    const std::string t = trim(field);
    std::size_t used = 0;
    long value = 0;
    try { value = std::stol(t, &used); }
    catch (const std::exception&) { throw std::runtime_error("bad integer '" + t + "' in " + where); }
    if (used != t.size()) throw std::runtime_error("bad integer '" + t + "' in " + where);
    return static_cast<int>(value);
}

struct Csv {
    std::vector<std::string> header;
    std::vector<std::vector<std::string>> rows;
    std::string where;
};

Csv read_csv(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path);
    Csv csv;
    csv.where = path;
    std::string line;
    if (!std::getline(in, line)) throw std::runtime_error("missing header in " + path);
    csv.header = split_csv(line);
    for (auto& h : csv.header) h = trim(h);
    while (std::getline(in, line)) {
        if (trim(line).empty()) continue;
        auto row = split_csv(line);
        if (row.size() != csv.header.size()) {
            throw std::runtime_error("column count mismatch in " + path);
        }
        csv.rows.push_back(std::move(row));
    }
    return csv;
}

int col(const Csv& csv, const std::string& name) {
    for (std::size_t i = 0; i < csv.header.size(); ++i)
        if (csv.header[i] == name) return static_cast<int>(i);
    throw std::runtime_error("missing column '" + name + "' in " + csv.where);
}

std::string scell(const std::vector<std::string>& row, int i) {
    return trim(row[static_cast<std::size_t>(i)]);
}
double dcell(const std::vector<std::string>& row, int i, const std::string& where) {
    return parse_double(row[static_cast<std::size_t>(i)], where);
}
int icell(const std::vector<std::string>& row, int i, const std::string& where) {
    return parse_int(row[static_cast<std::size_t>(i)], where);
}

std::vector<int> parse_options(const std::string& field, const std::string& where) {
    std::vector<int> out;
    std::string token;
    std::istringstream ss(field);
    while (std::getline(ss, token, '|')) {
        const std::string t = trim(token);
        if (t.empty()) continue;
        out.push_back(parse_int(t, where));
    }
    if (out.empty()) throw std::runtime_error("no receiver options in " + where);
    return out;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (char raw : s) {
        const unsigned char c = static_cast<unsigned char>(raw);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string range_str(const Range& r, int digits = 4) {
    return "[" + num(r.lo, digits) + "," + num(r.hi, digits) + "]";
}

double force_error_for(const Fixtures& fx, int face, int cell) {
    const auto* p = fx.cell(face == 0 ? "lower" : "handoff", cell);
    return p ? p->force_error : 0.0;
}

bool voucher_ok(const Range& interval, const Range& voucher) {
    return !interval.intersect(voucher).empty();
}

}  // namespace

// ---------------------------------------------------------------------------
// Fixture lookup
// ---------------------------------------------------------------------------
const LoadRecord* Fixtures::load(const std::string& crate) const {
    for (const auto& l : loads) if (l.crate == crate) return &l;
    return nullptr;
}
const Reservation* Fixtures::reservation(const std::string& crate) const {
    for (const auto& r : reservations) if (r.crate == crate) return &r;
    return nullptr;
}
const BenchWindow* Fixtures::window(const std::string& mode) const {
    for (const auto& w : windows) if (w.mode == mode) return &w;
    return nullptr;
}
const PanCell* Fixtures::cell(const std::string& fixture, int c) const {
    for (const auto& p : pan) if (p.fixture == fixture && p.cell == c) return &p;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
bool parse_transcript(const std::string& text, BenchCase* out, std::string* error) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line)) { if (error) *error = "empty transcript"; return false; }
    {
        std::istringstream head(line);
        std::string name;
        long long count = 0;
        std::string extra;
        if (!(head >> name >> count)) { if (error) *error = "bad header"; return false; }
        if (head >> extra) { if (error) *error = "trailing tokens in header"; return false; }
        out->label = name;
        if (count <= 0 || count > Device::kMaxRecords) {
            if (error) *error = "declared count out of range";
            return false;
        }
        out->declared = static_cast<std::size_t>(count);
    }
    std::vector<std::string> lines;
    while (std::getline(in, line)) {
        if (trim(line).empty()) continue;
        lines.push_back(line);
    }
    if (lines.size() < out->declared) { if (error) *error = "fewer records than declared"; return false; }
    for (std::size_t i = 0; i < out->declared; ++i) {
        std::istringstream row(lines[i]);
        BenchRecord r;
        std::string extra;
        if (!(row >> r.contact >> r.elapsed >> r.reading >> r.steady)) {
            if (error) *error = "bad record " + std::to_string(i);
            return false;
        }
        if (row >> extra) { if (error) *error = "trailing token in record " + std::to_string(i); return false; }
        out->records.push_back(r);
    }
    return true;
}

bool run_bench_elf(const std::string& elf_path, const std::string& case_path,
                   int* exit_code, std::string* stdout_text) {
    const std::string command = "'" + elf_path + "' < '" + case_path + "' 2>/dev/null";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) return false;
    char buffer[1024];
    std::string text;
    while (std::fgets(buffer, sizeof buffer, pipe)) text += buffer;
    const int status = pclose(pipe);
    if (status == -1 || !WIFEXITED(status)) return false;
    *exit_code = WEXITSTATUS(status);
    *stdout_text = text;
    return true;
}

Fixtures load_fixtures(const std::string& root, const std::string& west_case,
                       const std::string& east_case) {
    Fixtures fx;
    {
        Csv csv = read_csv(root + "/data/loads.csv");
        const int c_crate = col(csv, "crate"), c_from = col(csv, "window_from_s");
        const int c_until = col(csv, "window_until_s"), c_recv = col(csv, "receiver_options");
        const int c_ref = col(csv, "issued_tare_ref"), c_unc = col(csv, "max_uncertainty_kg");
        const int c_late = col(csv, "latest_s");
        for (const auto& row : csv.rows) {
            LoadRecord l;
            l.crate = scell(row, c_crate);
            l.window_from = dcell(row, c_from, csv.where);
            l.window_until = dcell(row, c_until, csv.where);
            l.receiver_options = parse_options(scell(row, c_recv), csv.where);
            l.issued_tare_ref = icell(row, c_ref, csv.where);
            l.max_uncertainty = dcell(row, c_unc, csv.where);
            l.latest = dcell(row, c_late, csv.where);
            if (l.crate.empty()) throw std::runtime_error("empty crate name");
            if (l.window_from > l.window_until) throw std::runtime_error("inverted window for " + l.crate);
            if (l.max_uncertainty < 0) throw std::runtime_error("negative uncertainty");
            if (fx.load(l.crate)) throw std::runtime_error("duplicate crate " + l.crate);
            fx.loads.push_back(std::move(l));
        }
    }
    {
        Csv csv = read_csv(root + "/data/tare_register.csv");
        const int c_ref = col(csv, "ref"), c_recv = col(csv, "receiver");
        const int c_from = col(csv, "from_s"), c_to = col(csv, "to_s"), c_unc = col(csv, "uncertainty_kg");
        for (const auto& row : csv.rows) {
            TareRow t;
            t.ref = icell(row, c_ref, csv.where);
            t.receiver = icell(row, c_recv, csv.where);
            t.from = dcell(row, c_from, csv.where);
            t.to = dcell(row, c_to, csv.where);
            t.uncertainty = dcell(row, c_unc, csv.where);
            if (t.uncertainty < 0) throw std::runtime_error("negative tare uncertainty");
            if (t.from > t.to) throw std::runtime_error("inverted tare validity");
            fx.tares.push_back(t);
        }
    }
    {
        Csv csv = read_csv(root + "/data/bench_windows.csv");
        const int c_mode = col(csv, "mode"), c_e = col(csv, "earliest_s");
        const int c_d = col(csv, "duration_s"), c_u = col(csv, "available_until_s");
        const int c_s = col(csv, "crates_per_slot");
        for (const auto& row : csv.rows) {
            BenchWindow w;
            w.mode = scell(row, c_mode);
            w.earliest = dcell(row, c_e, csv.where);
            w.duration = dcell(row, c_d, csv.where);
            w.available_until = dcell(row, c_u, csv.where);
            w.crates_per_slot = icell(row, c_s, csv.where);
            if (w.duration < 0 || w.crates_per_slot <= 0) throw std::runtime_error("bad bench window " + w.mode);
            if (fx.window(w.mode)) throw std::runtime_error("duplicate bench mode " + w.mode);
            fx.windows.push_back(std::move(w));
        }
    }
    {
        Csv csv = read_csv(root + "/combinations/pan_geometry.csv");
        const int c_f = col(csv, "fixture"), c_c = col(csv, "cell"), c_x = col(csv, "x_m");
        const int c_y = col(csv, "y_m"), c_e = col(csv, "force_error_kg");
        const int c_lo = col(csv, "low_support_kg"), c_hi = col(csv, "high_support_kg");
        for (const auto& row : csv.rows) {
            PanCell p;
            p.fixture = scell(row, c_f);
            p.cell = icell(row, c_c, csv.where);
            p.x = dcell(row, c_x, csv.where);
            p.y = dcell(row, c_y, csv.where);
            p.force_error = dcell(row, c_e, csv.where);
            p.low_support = dcell(row, c_lo, csv.where);
            p.high_support = dcell(row, c_hi, csv.where);
            if (p.force_error < 0 || p.low_support > p.high_support)
                throw std::runtime_error("bad pan cell " + p.fixture);
            fx.pan.push_back(std::move(p));
        }
    }
    {
        Csv csv = read_csv(root + "/combinations/observed_motions.csv");
        const int c_crate = col(csv, "crate"), c_s = col(csv, "sample");
        const int c_from = col(csv, "from_s"), c_to = col(csv, "to_s");
        const int c_x0 = col(csv, "center_x_lo_m"), c_x1 = col(csv, "center_x_hi_m");
        const int c_y0 = col(csv, "center_y_lo_m"), c_y1 = col(csv, "center_y_hi_m");
        for (const auto& row : csv.rows) {
            MotionRow m;
            m.crate = scell(row, c_crate);
            m.sample = icell(row, c_s, csv.where);
            m.from = dcell(row, c_from, csv.where);
            m.to = dcell(row, c_to, csv.where);
            m.x_lo = dcell(row, c_x0, csv.where);
            m.x_hi = dcell(row, c_x1, csv.where);
            m.y_lo = dcell(row, c_y0, csv.where);
            m.y_hi = dcell(row, c_y1, csv.where);
            if (m.x_lo > m.x_hi || m.y_lo > m.y_hi || m.from > m.to)
                throw std::runtime_error("inverted motion range for sample " + std::to_string(m.sample));
            fx.motions.push_back(std::move(m));
        }
    }
    {
        Csv csv = read_csv(root + "/combinations/reservations.csv");
        const int c_p = col(csv, "precedence"), c_o = col(csv, "order");
        const int c_b = col(csv, "before_s"), c_a = col(csv, "after_s");
        const int c_req = col(csv, "required_net_weight"), c_un = col(csv, "max_unsettled_kg");
        for (const auto& row : csv.rows) {
            Reservation r;
            r.crate = scell(row, c_p);
            r.order = scell(row, c_o);
            r.before = dcell(row, c_b, csv.where);
            r.after = dcell(row, c_a, csv.where);
            r.required_net = dcell(row, c_req, csv.where);
            r.max_unsettled = dcell(row, c_un, csv.where);
            if (r.before > r.after) throw std::runtime_error("inverted reservation window");
            if (r.max_unsettled < 0) throw std::runtime_error("negative unsettled mass");
            if (fx.reservation(r.crate)) throw std::runtime_error("duplicate reservation " + r.crate);
            fx.reservations.push_back(std::move(r));
        }
    }
    for (const auto& l : fx.loads)
        if (!fx.reservation(l.crate)) throw std::runtime_error("no reservation row for " + l.crate);

    const std::array<std::pair<std::string, std::string>, 2> paths{{
        {"west", west_case}, {"east", east_case}}};
    for (const auto& [key, rel] : paths) {
        const std::string path = (rel.size() > 1 && rel[0] == '/') ? rel : root + "/" + rel;
        std::ifstream in(path);
        if (!in) throw std::runtime_error("cannot open bench case " + rel);
        std::stringstream buffer;
        buffer << in.rdbuf();
        BenchCase bc;
        bc.key = key;
        bc.path = rel;
        std::string error;
        bc.parsed = parse_transcript(buffer.str(), &bc, &error);
        bc.parse_error = error;
        if (!bc.parsed) {
            // A malformed transcript is an input error, not an unresolved
            // audit: refuse it rather than silently reporting no evidence.
            throw std::runtime_error("malformed bench case " + rel + ": " + error);
        }
        const auto r = Device::replay(bc.label, bc.records);
        bc.model_valid = r.valid;
        bc.model_exit = r.exit_code;
        bc.model_stdout = r.stdout_text;
        fx.cases[key] = std::move(bc);
    }
    return fx;
}

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------
bool Device::validates(const BenchRecord& r) {
    if (r.contact < 0 || r.contact > 3) return false;
    if (!std::isfinite(r.elapsed) || !std::isfinite(r.reading) || !std::isfinite(r.steady)) return false;
    if (r.elapsed < 0) return false;
    if (r.reading < 0 || r.reading > 250.0) return false;
    if (std::fabs(r.steady) > 1.0) return false;
    return true;
}

bool Device::previous_pad_pressing(const std::string& label, std::size_t index) {
    // Recovered from the binary: the east channel still carries the previous
    // pad on records 4, 5 and 8.
    if (label != "east") return false;
    return index == 4 || index == 5 || index == 8;
}

double Device::hidden_tare(const std::string& label, std::size_t index, const BenchRecord& r) {
    // Exclusive branch, not additive: previous-pad records use a flat pad
    // offset; all other records use the steady-scaled offset.
    const double base = previous_pad_pressing(label, index) ? kPadOffset : kSteadyScale * r.steady;
    return kTicketTare + base;
}

double Device::hidden_payload(const std::string& label, std::size_t index, const BenchRecord& r) {
    return r.reading - hidden_tare(label, index, r);
}

Device::Replay Device::replay(const std::string& label, const std::vector<BenchRecord>& records) {
    Replay out;
    out.exit_code = 2;
    if (label != "west" && label != "east") return out;
    if (records.empty() || records.size() > static_cast<std::size_t>(kMaxRecords)) return out;
    double sum = 0;
    for (const auto& r : records) {
        if (!validates(r)) return out;
        sum += r.reading;
    }
    const double gross = sum / static_cast<double>(records.size());
    const double net = gross - kTicketTare;
    std::ostringstream os;
    os << std::fixed << std::setprecision(1);
    os << "ticket gross=" << gross << " tare=30.0 net=" << net << " stable=yes";
    out.valid = true;
    out.exit_code = 0;
    out.gross = gross;
    out.net = net;
    out.stdout_text = os.str();
    return out;
}

// ---------------------------------------------------------------------------
// Merge
// ---------------------------------------------------------------------------
std::vector<Sample> merge(const Fixtures& fx, std::vector<std::string>* diagnostics) {
    std::vector<Sample> out;
    auto note = [&](const std::string& s) { if (diagnostics) diagnostics->push_back(s); };
    const auto& west = fx.cases.at("west");
    const auto& east = fx.cases.at("east");
    if (!west.parsed || !east.parsed) {
        note("a transcript could not be parsed; no merged evidence");
        return out;
    }
    if (!west.model_valid || !east.model_valid) {
        note("a transcript was rejected by the instrument model; no merged evidence");
        return out;
    }
    if (west.records.size() != east.records.size()) note("transcripts differ in length; merging the common prefix");
    const std::size_t n = std::min(west.records.size(), east.records.size());
    for (std::size_t i = 0; i < n; ++i) {
        const auto& w = west.records[i];
        const auto& e = east.records[i];
        Sample s;
        s.index = static_cast<int>(i);
        s.contact = w.contact;
        s.elapsed = w.elapsed;
        s.face = w.contact / 2;
        s.cell = w.contact % 2;
        s.receiver = w.contact % 2;
        s.payload_west = Device::hidden_payload("west", i, w);
        s.payload_east = Device::hidden_payload("east", i, e);
        s.stale_east = Device::previous_pad_pressing("east", i);
        s.force_error = force_error_for(fx, s.face, s.cell);
        s.present = (w.contact == e.contact) && std::fabs(w.elapsed - e.elapsed) < 1e-9 &&
                    std::fabs(w.reading - e.reading) < 1e-9;
        // Fresh estimate: the east pad, when present, is removed by adding the
        // pad offset back; this leaves the steady-corrected value.
        const double corrected_east = s.payload_east + (s.stale_east ? Device::kPadOffset : 0.0);
        s.disagreement = std::fabs(s.payload_west - corrected_east);
        s.consistent = s.present && s.disagreement <= 2.0 * s.force_error + 1e-9;
        if (w.contact != e.contact) note("sample " + std::to_string(i) + ": contact mismatch between transcripts");
        if (std::fabs(w.elapsed - e.elapsed) >= 1e-9) note("sample " + std::to_string(i) + ": elapsed mismatch");
        if (s.stale_east) note("sample " + std::to_string(i) + ": east channel still pressing the previous pad");
        out.push_back(s);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Occurrences: one weighing of one pan face (two redundant cell channels).
// ---------------------------------------------------------------------------
std::vector<Occurrence> build_occurrences(const Fixtures& fx, const std::vector<Sample>& samples) {
    (void)fx;
    std::vector<Occurrence> occ;
    for (std::size_t i = 0; i + 1 < samples.size(); i += 2) {
        const Sample& a = samples[i];
        const Sample& b = samples[i + 1];
        if (!a.present || !b.present || a.face != b.face) continue;
        Occurrence o;
        o.id = static_cast<int>(occ.size());
        o.face = a.face;
        o.from = a.elapsed;
        o.to = b.elapsed;
        o.samples = {a.index, b.index};
        const double e0 = a.force_error, e1 = b.force_error;
        const double mean_force_error = 0.5 * (e0 + e1);
        // Platform net estimate from the redundant pair (mean), with the
        // half-spread of the pair and the force budget as uncertainty.
        const double half_spread = 0.5 * std::fabs(a.payload_west - b.payload_west);
        o.center = 0.5 * (a.payload_west + b.payload_west);
        o.cell_force[0] = a.payload_west;
        o.cell_force[1] = b.payload_west;
        o.uncertainty = std::sqrt(half_spread * half_spread + mean_force_error * mean_force_error);
        o.payload = {o.center - o.uncertainty, o.center + o.uncertainty};
        if (a.stale_east || b.stale_east) {
            o.has_stale = true;
            // Low take: only the stale cells contribute, using the east channel
            // with the pad offset still applied (the previous crate's residual).
            double sum = 0; int count = 0; double half = 0;
            if (a.stale_east) { sum += a.payload_east; half += 0.5 * std::fabs(a.payload_east - a.payload_west); ++count; }
            if (b.stale_east) { sum += b.payload_east; half += 0.5 * std::fabs(b.payload_east - b.payload_west); ++count; }
            o.stale_center = count ? sum / count : o.center;
            o.stale_payload = {o.stale_center - std::sqrt(half * half + mean_force_error * mean_force_error),
                               o.stale_center + std::sqrt(half * half + mean_force_error * mean_force_error)};
        }
        occ.push_back(std::move(o));
    }
    return occ;
}

// ---------------------------------------------------------------------------
// Tare qualification and ledger
// ---------------------------------------------------------------------------
TareQual qualify_tare(const Fixtures& fx, const std::string& crate, int receiver, double t) {
    TareQual q;
    const LoadRecord* l = fx.load(crate);
    if (!l) return q;
    q.ref = l->issued_tare_ref;
    q.receiver = receiver;
    for (const auto& row : fx.tares) {
        if (row.ref != l->issued_tare_ref || row.receiver != receiver) continue;
        q.valid_at = {row.from, row.to};
        if (t >= row.from - kEps && t <= row.to + kEps) {
            q.usable = true;
            q.uncertainty = row.uncertainty;
        }
        break;
    }
    return q;
}

namespace {

// Crates that may own an occurrence: the occurrence time lies in the crate
// window, both receiver slots have a live tare for the issued reference, the
// tare uncertainty is within budget, and the receiver is an allowed option.
std::vector<std::string> owners_of(const Fixtures& fx, const Occurrence& o) {
    std::vector<std::string> owners;
    for (const auto& l : fx.loads) {
        if (o.to < l.window_from - kEps || o.from > l.window_until + kEps) continue;
        bool ok = true;
        for (int cell = 0; cell < 2; ++cell) {
            const double t = (cell == 0) ? o.from : o.to;
            const TareQual q = qualify_tare(fx, l.crate, cell, t);
            if (!q.usable || q.uncertainty > l.max_uncertainty + kEps) ok = false;
            bool allowed = false;
            for (int r : l.receiver_options) if (r == cell) allowed = true;
            if (!allowed) ok = false;
        }
        if (ok) owners.push_back(l.crate);
    }
    return owners;
}

}  // namespace

std::map<std::string, CrateLedger> build_ledgers(const Fixtures& fx,
                                                 const std::vector<Occurrence>& occ) {
    std::map<std::string, CrateLedger> out;
    for (const auto& l : fx.loads) {
        CrateLedger led;
        led.crate = l.crate;
        led.issued_ref = l.issued_tare_ref;
        led.window = {l.window_from, l.window_until};
        const Reservation* r = fx.reservation(l.crate);
        led.required_net = r->required_net;
        led.max_unsettled = r->max_unsettled;
        led.voucher = {r->required_net - r->max_unsettled, r->required_net + r->max_unsettled};
        led.latest = l.latest;
        led.before = r->before;
        led.after = r->after;
        led.receivers.insert(l.receiver_options.begin(), l.receiver_options.end());
        out[l.crate] = std::move(led);
    }
    for (const auto& o : occ) {
        const auto owners = owners_of(fx, o);
        for (auto& [name, led] : out) {
            const LoadRecord* l = fx.load(name);
            const bool in_window = !(o.to < l->window_from - kEps || o.from > l->window_until + kEps);
            if (!in_window) continue;
            const bool owner = std::find(owners.begin(), owners.end(), name) != owners.end();
            if (owner && owners.size() == 1) led.exclusive.push_back(o.id);
            if (owner && owners.size() >= 2) led.contested.push_back(o.id);
            if (!owner) led.unqualified.push_back(o.id);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Weight
//
// Each occurrence is one independent weighing of a pan face. Repeated
// occurrences are redundant observations of the same physical net, so the
// crate's net is their mean, not their sum: summing them would double count a
// segment that has already been weighed. Two sources of double counting are
// tracked explicitly:
//   * cell redundancy  -- the two cells of a face are one weighing;
//   * pad persistence  -- a stale east take still carries the previous crate's
//                         2.3 kg pad; crediting it as a fresh net repeats it.
// ---------------------------------------------------------------------------
WeightModel weigh(const std::vector<Occurrence>& occ, const std::map<int, std::string>& owners,
                  const std::string& crate, bool allow_stale) {
    WeightModel m;
    double sum = 0, sq = 0;
    for (const auto& o : occ) {
        const auto it = owners.find(o.id);
        if (it == owners.end() || it->second != crate) continue;
        double center = o.center;
        double u = o.uncertainty;
        if (allow_stale && o.has_stale) {
            // Optimistic reading: let the stale low take stand in for the crate.
            // The spread between fresh and stale is folded into the uncertainty.
            center = o.stale_center;
            u = std::sqrt(o.uncertainty * o.uncertainty +
                          std::pow(o.stale_center - o.center, 2.0));
        }
        sum += center;
        sq += u * u;
        m.credited_occurrences.push_back(o.id);
        ++m.observations;
    }
    if (m.observations == 0) return m;
    m.has_evidence = true;
    const double n = static_cast<double>(m.observations);
    m.center = sum / n;
    m.uncertainty = std::sqrt(sq) / n;  // standard error of the mean
    m.strict = {m.center - m.uncertainty, m.center + m.uncertainty};
    m.optimistic = m.strict;
    return m;
}

AssignmentSpace enumerate(const std::vector<Occurrence>& occ,
                          const std::map<std::string, CrateLedger>& ledgers, std::size_t cap) {
    AssignmentSpace space;
    std::vector<std::string> crates;
    for (const auto& [name, _] : ledgers) crates.push_back(name);

    std::vector<Occurrence> contested;
    std::map<int, std::string> fixed;
    for (const auto& o : occ) {
        if (o.owners.empty()) continue;
        if (o.owners.size() == 1) fixed[o.id] = o.owners[0];
        else contested.push_back(o);
    }
    space.contested_occurrences = contested.size();

    // Options per contested occurrence: each legitimate owner, or "skip" (the
    // segment is retained on an existing ticket and must not be re-credited).
    std::size_t total = 1;
    for (const auto& o : contested) {
        const std::size_t options = o.owners.size() + 1;
        if (total > cap / options) { space.truncated = true; return space; }
        total *= options;
    }

    std::vector<std::size_t> idx(contested.size(), 0);
    while (true) {
        std::map<int, std::string> owners = fixed;
        for (std::size_t i = 0; i < contested.size(); ++i) {
            owners[contested[i].id] = (idx[i] < contested[i].owners.size())
                                          ? contested[i].owners[idx[i]] : "";
        }
        Assignment a;
        a.owners = owners;
        // A contested occurrence may be owned by one crate; if two owners both
        // claim it, the segment is counted twice.
        for (const auto& name : crates) {
            a.strict[name] = weigh(occ, owners, name, false);
            a.optimistic[name] = weigh(occ, owners, name, true);
            const auto& voucher = ledgers.at(name).voucher;
            a.fits_strict[name] = a.strict[name].has_evidence &&
                                  voucher_ok(a.strict[name].strict, voucher);
            a.fits_optimistic[name] = a.optimistic[name].has_evidence &&
                                      voucher_ok(a.optimistic[name].strict, voucher);
        }
        space.assignments.push_back(std::move(a));

        std::size_t pos = 0;
        while (pos < contested.size()) {
            ++idx[pos];
            if (idx[pos] < contested[pos].owners.size() + 1) break;
            idx[pos] = 0;
            ++pos;
        }
        if (pos == contested.size()) break;
    }

    for (const auto& name : crates) {
        bool any_s = false, any_o = false, all_s = true, all_o = true, first = true;
        Range sh, oh;
        space.fitting[name];  // ensure the key exists even if it never fits
        for (std::size_t k = 0; k < space.assignments.size(); ++k) {
            const auto& a = space.assignments[k];
            const auto& s = a.strict.at(name);
            const auto& o = a.optimistic.at(name);
            if (s.has_evidence) {
                sh = first ? s.strict : sh.hull(s.strict);
                oh = first ? o.strict : oh.hull(o.strict);
                first = false;
            }
            if (a.fits_strict.at(name)) { any_s = true; space.fitting[name].push_back(k); }
            else all_s = false;
            if (a.fits_optimistic.at(name)) any_o = true;
            else all_o = false;
        }
        space.strict_hull[name] = sh;
        space.optimistic_hull[name] = oh;
        space.any_strict[name] = any_s;
        space.any_optimistic[name] = any_o;
        space.all_strict[name] = all_s;
        space.all_optimistic[name] = all_o;
    }
    for (std::size_t k = 0; k < space.assignments.size(); ++k) {
        bool js = true, jo = true;
        for (const auto& name : crates) {
            if (!space.assignments[k].fits_strict.at(name)) js = false;
            if (!space.assignments[k].fits_optimistic.at(name)) jo = false;
        }
        if (js) space.joint_strict.push_back(k);
        if (jo) space.joint_optimistic.push_back(k);
    }
    return space;
}

// ---------------------------------------------------------------------------
// Pan geometry
//
// Each occurrence is one weighing of one pan face. The two cell readings give
// the centre of force along that face:
//     x_face = (x0*F0 + x1*F1) / (F0 + F1)
// The two faces (lower pan, handoff pan) are mounted in different affine
// frames, so the handoff centre is mapped into the lower frame before the
// observed crate-motion boxes (which are given in a single world frame) are
// compared. The mapping is a 1-D similarity fit from the two cell coordinates.
//
// The motion rows are tested only for consistency, never for identity: two
// fragments carrying the same sample number are not paired into one crate.
// ---------------------------------------------------------------------------
GeometryReport analyse_geometry(const Fixtures& fx, const std::vector<Sample>& samples,
                                const std::vector<Occurrence>& occ) {
    (void)samples;
    GeometryReport report;

    const auto* lo0 = fx.cell("lower", 0);
    const auto* lo1 = fx.cell("lower", 1);
    const auto* ho0 = fx.cell("handoff", 0);
    const auto* ho1 = fx.cell("handoff", 1);
    if (!lo0 || !lo1 || !ho0 || !ho1) {
        report.verdict = "pan geometry incomplete";
        return report;
    }
    // Fit handoff x -> lower x from the two corresponding cells.
    const double scale = (lo1->x - lo0->x) / (ho1->x - ho0->x);
    report.fit.scale = scale;
    report.fit.offset = lo0->x - scale * ho0->x;
    report.fit.dy = lo0->y - ho0->y;
    const double res0 = lo0->x - (scale * ho0->x + report.fit.offset);
    const double res1 = lo1->x - (scale * ho1->x + report.fit.offset);
    report.fit.residual = std::max(std::fabs(res0), std::fabs(res1));
    report.fit.valid = true;

    auto map_to_lower = [&](int face, double x) {
        return face == 0 ? x : scale * x + report.fit.offset;
    };

    for (const auto& o : occ) {
        const auto* c0 = fx.cell(o.face == 0 ? "lower" : "handoff", 0);
        const auto* c1 = fx.cell(o.face == 0 ? "lower" : "handoff", 1);
        if (!c0 || !c1) continue;
        const double f0 = o.cell_force[0];
        const double f1 = o.cell_force[1];
        const double total = f0 + f1;
        MomentBand b;
        b.occurrence = o.id;
        b.face = o.face;
        b.total = total;
        if (std::fabs(total) < 1e-9) { b.degenerate = true; report.bands.push_back(b); continue; }
        const double x_face = (c0->x * f0 + c1->x * f1) / total;
        b.x_face = x_face;
        b.x_common = map_to_lower(o.face, x_face);
        // The lever-arm uncertainty from the force budget: dx/dFi = (xi - x)/total.
        const double dx0 = std::fabs(c0->x - x_face) / std::fabs(total) * c0->force_error;
        const double dx1 = std::fabs(c1->x - x_face) / std::fabs(total) * c1->force_error;
        const double tol = dx0 + dx1 + report.fit.residual;
        b.band = {b.x_common - tol, b.x_common + tol};
        // Degenerate when the two force shares are so close to 50/50 that the
        // tolerance swamps the separation the position is meant to provide.
        b.degenerate = tol > 0.25 * std::fabs(c1->x - c0->x);
        report.bands.push_back(b);
    }

    std::map<int, const Occurrence*> by_id;
    for (const auto& o : occ) by_id[o.id] = &o;

    for (const auto& b : report.bands) {
        const auto it = by_id.find(b.occurrence);
        if (it == by_id.end()) continue;
        const Occurrence& o = *it->second;
        if (o.owners.size() >= 2) ++report.contested_occurrences;
        std::set<std::string> labels;
        for (const auto& m : fx.motions) {
            PositionRow row;
            row.occurrence = b.occurrence;
            row.label = m.crate;
            row.from = o.from;
            row.to = o.to;
            row.x_lo = m.x_lo;
            row.x_hi = m.x_hi;
            row.time_overlap = !(m.to < o.from - kEps || m.from > o.to + kEps);
            row.contains_band = !b.degenerate && row.time_overlap &&
                                !Range{m.x_lo, m.x_hi}.intersect(b.band).empty();
            report.rows.push_back(row);
            if (row.contains_band) {
                ++report.matching_rows;
                labels.insert(m.crate);
            }
        }
        report.compatible_labels[b.occurrence] = std::vector<std::string>(labels.begin(), labels.end());
        if (o.owners.size() >= 2 && labels.size() != 1) ++report.ambiguous_occurrences;
    }

    // Position separates the crates only if every contested occurrence is
    // covered by exactly one label's motion box. Duplicate sample numbers are
    // never used to pair fragments.
    report.separates_crates = report.contested_occurrences > 0 &&
                              report.ambiguous_occurrences == 0;
    if (report.bands.empty()) {
        report.verdict = "no pan observations";
    } else if (report.separates_crates) {
        report.verdict = "position alone separates the crates";
    } else if (report.matching_rows == 0) {
        report.verdict = "no motion box covers the observed moment bands; "
                         "position cannot attribute the shared occurrences";
    } else {
        report.verdict = "position leaves shared occurrences ambiguous; a reweigh is required";
    }

    // Window boundaries: contacts in only one crate's window are unambiguous;
    // the overlap is where position/identity must be resolved by other means.
    for (const auto& l : fx.loads) {
        for (const auto& other : fx.loads) {
            if (l.crate == other.crate) continue;
            const Range a = {l.window_from, l.window_until};
            const Range b = {other.window_from, other.window_until};
            const double overlap_lo = std::max(a.lo, b.lo);
            const double overlap_hi = std::min(a.hi, b.hi);
            if (overlap_lo > overlap_hi + kEps) continue;
            // Only describe the ordering once (l before other).
            if (!(a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi))) continue;

            std::ostringstream os;
            os << "contacts in [" << num(overlap_lo, 3) << "," << num(overlap_hi, 3)
               << "] are inside both " << l.crate << " and " << other.crate
               << " windows and are ambiguous";
            const double early_hi = overlap_lo;    // exclusive to l
            const double late_lo = overlap_hi;     // exclusive to other
            if (early_hi > a.lo + kEps)
                os << "; contacts before " << num(early_hi, 3) << " belong only to " << l.crate;
            if (b.hi > late_lo + kEps)
                os << "; contacts after " << num(late_lo, 3) << " belong only to " << other.crate;
            report.separating_contact = os.str();
            if (early_hi > a.lo + kEps) {
                report.separating_setting = "a reweigh inside " + l.crate + "'s exclusive window [" +
                                            num(a.lo, 3) + "," + num(early_hi, 3) + "] separates it";
            } else if (b.hi > late_lo + kEps) {
                report.separating_setting = "a reweigh inside " + other.crate + "'s exclusive window [" +
                                            num(late_lo, 3) + "," + num(b.hi, 3) + "] separates it";
            }
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// Timelines
// ---------------------------------------------------------------------------
SeparatingChoice find_separating_choice(const AssignmentSpace& space) {
    SeparatingChoice choice;
    if (space.joint_optimistic.empty() || !space.joint_strict.empty()) {
        // Either no optimistic explanation works at all, or a strict one does;
        // there is nothing to separate.
        return choice;
    }
    const auto& opt = space.assignments[space.joint_optimistic.front()];
    // Find a contested occurrence such that moving it to a different cell of the
    // partition breaks at least one crate's optimistic fit. Enumerate the
    // partitions that are NOT joint-feasible and locate the first occurrence
    // whose owner differs from the optimistic optimum.
    for (std::size_t k = 0; k < space.assignments.size(); ++k) {
        bool feasible = true;
        for (const auto& [name, ok] : space.assignments[k].fits_optimistic)
            if (!ok) feasible = false;
        if (feasible) continue;
        for (const auto& [id, owner] : space.assignments[k].owners) {
            const auto it = opt.owners.find(id);
            if (it == opt.owners.end()) continue;
            if (it->second != owner) {
                choice.found = true;
                choice.occurrence = id;
                choice.from_crate = it->second;
                choice.to_crate = owner.empty() ? "(retained)" : owner;
                std::ostringstream os;
                os << "the optimistic optimum assigns occurrence " << id << " to "
                   << choice.from_crate << "; any compatible explanation that assigns it to "
                   << choice.to_crate << " breaks the joint verdict. A reweigh of this contact "
                      "during the " << choice.to_crate << " window separates the crates without "
                      "moving the whole group to the static bench";
                choice.note = os.str();
                return choice;
            }
        }
    }
    return choice;
}

std::map<std::string, Timeline> build_timelines(const Fixtures& fx,
                                                const std::vector<Sample>& samples,
                                                const std::vector<Occurrence>& occ) {
    std::map<std::string, Timeline> out;
    for (const auto& l : fx.loads) {
        Timeline t;
        t.crate = l.crate;
        std::vector<double> times;
        for (const auto& s : samples) {
            if (!s.present) continue;
            if (s.elapsed < l.window_from - kEps || s.elapsed > l.window_until + kEps) continue;
            times.push_back(s.elapsed);
        }
        std::sort(times.begin(), times.end());
        t.samples = times.size();
        for (const auto& o : occ) {
            if (o.from >= l.window_from - kEps && o.to <= l.window_until + kEps) ++t.occurrences;
        }
        if (!times.empty()) { t.first = times.front(); t.last = times.back(); }
        // Gaps larger than 1.5x the median spacing.
        if (times.size() >= 3) {
            std::vector<double> d;
            for (std::size_t i = 1; i < times.size(); ++i) d.push_back(times[i] - times[i - 1]);
            std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
            const double med = d[d.size() / 2];
            for (std::size_t i = 1; i < times.size(); ++i) {
                if (times[i] - times[i - 1] > 1.5 * med + 1e-9)
                    t.gaps.push_back("gap " + num(times[i - 1], 3) + "-" + num(times[i], 3));
            }
        }
        // Completeness also requires every in-window contact to have a live tare.
        bool tare_ok = true;
        for (const auto& s : samples) {
            if (!s.present) continue;
            if (s.elapsed < l.window_from - kEps || s.elapsed > l.window_until + kEps) continue;
            if (!qualify_tare(fx, l.crate, s.receiver, s.elapsed).usable) tare_ok = false;
        }
        t.complete = t.samples > 0 && t.gaps.empty() && tare_ok;
        out[l.crate] = std::move(t);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Dispositions
// ---------------------------------------------------------------------------
namespace {

bool any_double_settled(const std::map<std::string, std::vector<int>>& s) {
    std::map<int, int> count;
    for (const auto& [_, ids] : s) for (int id : ids) ++count[id];
    for (const auto& [_, c] : count) if (c > 1) return true;
    return false;
}

}  // namespace

DispositionPair plan_dispositions(const Fixtures& fx,
                                  const std::map<std::string, CrateLedger>& ledgers,
                                  const AssignmentSpace& space) {
    DispositionPair pair;
    const BenchWindow* partial = fx.window("partial");
    const BenchWindow* separate = fx.window("separate");
    if (!partial || !separate) throw std::runtime_error("missing bench window modes");

    std::vector<std::string> crates;
    for (const auto& [name, _] : ledgers) crates.push_back(name);

    // Choose the partition used for settlement: prefer one under which every
    // crate reconciles strictly; else one that is joint-optimistic; else the
    // first partition. This is the "most optimistic explanation" the spec asks
    // us to test, and the per-crate any/all flags below show whether it is
    // unique.
    std::size_t chosen = 0;
    if (!space.joint_strict.empty()) chosen = space.joint_strict.front();
    else if (!space.joint_optimistic.empty()) chosen = space.joint_optimistic.front();

    // ---- Determine which crates can keep their existing ticket ----
    // A crate is retained only when *some* partition leaves its strict interval
    // inside the voucher, i.e. its evidence does not need a fresh weighing.
    for (const auto& name : crates) {
        const bool strict_ok = space.any_strict.count(name) && space.any_strict.at(name);
        if (strict_ok) pair.partial.retained.push_back(name);
        else pair.partial.reweighed.push_back(name);
    }
    // If every crate is retained there is nothing to reweigh; still model the
    // partial slot as a no-op that completes immediately.
    const bool nothing_to_reweigh = pair.partial.reweighed.empty();

    pair.partial.mode = partial->mode;
    pair.partial.crates_per_slot = partial->crates_per_slot;
    pair.partial.start = nothing_to_reweigh ? 0.0 : partial->earliest;
    pair.partial.finish = nothing_to_reweigh ? 0.0 : partial->earliest + partial->duration;
    pair.partial.available_until = partial->available_until;
    pair.partial.feasible = pair.partial.finish <= partial->available_until + kEps;

    pair.separate.mode = separate->mode;
    pair.separate.crates_per_slot = separate->crates_per_slot;
    pair.separate.start = separate->earliest;
    pair.separate.finish = separate->earliest + separate->duration;
    pair.separate.available_until = separate->available_until;
    pair.separate.feasible = pair.separate.finish <= separate->available_until + kEps;
    pair.separate.reweighed = crates;

    // ---- Settlement of each occurrence, once per disposition ----
    // Partial: the reweighed crate takes the contested occurrences as its fresh
    // measurement; retained crates keep only their exclusive occurrences. Every
    // occurrence is settled at most once.
    std::map<std::string, std::vector<int>> partial_settle, separate_settle;
    for (const auto& name : crates) {
        partial_settle[name] = ledgers.at(name).exclusive;
        separate_settle[name] = ledgers.at(name).exclusive;
    }
    // Assign each contested occurrence to exactly one reweighed crate, choosing
    // deterministically by the partition under test (fallback: first owner).
    std::map<int, std::string> chosen_owners;
    if (!space.assignments.empty()) chosen_owners = space.assignments[chosen].owners;
    for (const auto& o : ledgers.begin()->second.contested) {
        std::string target;
        const auto it = chosen_owners.find(o);
        if (it != chosen_owners.end() && !it->second.empty() &&
            std::find(pair.partial.reweighed.begin(), pair.partial.reweighed.end(), it->second) !=
                pair.partial.reweighed.end()) {
            target = it->second;
        }
        if (target.empty()) {
            for (const auto& name : pair.partial.reweighed)
                if (std::find(ledgers.at(name).contested.begin(), ledgers.at(name).contested.end(), o) !=
                    ledgers.at(name).contested.end()) { target = name; break; }
        }
        if (!target.empty()) partial_settle[target].push_back(o);

        // Separate bench: the static reweigh resolves it for the crate whose
        // evidence claims it; default to the first crate that lists it.
        std::string starget = target;
        if (starget.empty()) starget = crates.front();
        separate_settle[starget].push_back(o);
    }
    for (auto& [_, v] : partial_settle) { std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end()); }
    for (auto& [_, v] : separate_settle) { std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end()); }
    pair.partial.double_settles = any_double_settled(partial_settle);
    pair.separate.double_settles = any_double_settled(separate_settle);

    // ---- Net ranges and release times ----
    // Retained crate: its voucher-backed strict interval is unchanged and it can
    // be released as soon as its own window closes (measured_at). Reweighed
    // crate: the interval is the unresolved hull until the fresh measurement
    // lands at the slot finish.
    for (const auto& name : crates) {
        const auto& led = ledgers.at(name);
        const bool retained = std::find(pair.partial.retained.begin(), pair.partial.retained.end(), name) !=
                              pair.partial.retained.end();
        const Range strict = space.strict_hull.at(name);
        const Range opt = space.optimistic_hull.at(name);

        pair.partial.net[name] = retained ? strict : strict.hull(opt);
        pair.separate.net[name] = strict;  // static bench separates both

        const double p_measured = retained ? led.window.hi : pair.partial.finish;
        const double p_release = std::max({p_measured, led.before, 0.0});
        const double s_release = std::max({pair.separate.finish, led.before, 0.0});
        pair.partial.release[name] = p_release;
        pair.separate.release[name] = s_release;

        // Which old ticket segment survives the partial reweigh.
        pair.partial.retained_scope[name] = retained ? led.exclusive : std::vector<int>{};

        const bool on_time = p_release <= led.after + kEps && pair.partial.feasible;
        pair.partial.on_time[name] = on_time;
        const bool s_on_time = s_release <= led.after + kEps && pair.separate.feasible;
        pair.separate.on_time[name] = s_on_time;

        // "Now" = with the evidence already in hand, without waiting for the
        // reweigh slot. A retained crate qualifies; the separate bench resolves
        // nothing until its slot completes, so it transfers zero now.
        if (retained) ++pair.partial.transferable_now;
        ++pair.partial.transferable_total;
        ++pair.separate.transferable_total;
        if (s_on_time) ++pair.separate.transferable_after;
    }
    pair.partial.earliest_release = std::numeric_limits<double>::infinity();
    pair.separate.earliest_release = std::numeric_limits<double>::infinity();
    for (const auto& name : crates) {
        pair.partial.earliest_release = std::min(pair.partial.earliest_release, pair.partial.release.at(name));
        pair.separate.earliest_release = std::min(pair.separate.earliest_release, pair.separate.release.at(name));
    }

    // ---- Notes ----
    for (const auto& name : crates) {
        const auto& led = ledgers.at(name);
        const bool retained = std::find(pair.partial.retained.begin(), pair.partial.retained.end(), name) !=
                              pair.partial.retained.end();
        if (retained) {
            std::ostringstream os;
            os << name << " keeps its voucher; usable old segment = exclusive occurrences [";
            for (std::size_t i = 0; i < led.exclusive.size(); ++i)
                os << led.exclusive[i] << (i + 1 < led.exclusive.size() ? "," : "");
            os << "]";
            pair.partial.notes.push_back(os.str());
        } else {
            pair.partial.notes.push_back(name +
                " is reweighed; the shared occurrences are settled by that fresh weighing only");
        }
        const bool on_time = pair.partial.on_time.at(name);
        if (pair.partial.feasible && !on_time)
            pair.partial.notes.push_back(name + " misses its promised release time with the partial reweigh");
    }
    pair.partial.notes.push_back(pair.partial.double_settles ? "WARNING: a segment is settled twice"
                                                             : "no segment is settled twice");
    pair.separate.notes.push_back(pair.separate.double_settles ? "WARNING: a segment is settled twice"
                                                               : "no segment is settled twice");
    pair.separate.notes.push_back("the static bench occupies the next review window: earliest release " +
                                  num(pair.separate.earliest_release, 3));

    // ---- Recommendation ----
    // The partial slot is preferred when it transfers at least as many crates
    // now and finishes no later; otherwise the static bench wins on completeness
    // but costs the next review window.
    if (!pair.partial.feasible && !pair.separate.feasible) {
        pair.recommendation = "neither disposition fits its bench window";
    } else if (pair.partial.feasible && !pair.separate.feasible) {
        pair.recommendation = "prefer the partial reweigh";
    } else if (!pair.partial.feasible && pair.separate.feasible) {
        pair.recommendation = "prefer the separate static reweigh";
    } else if (pair.partial.double_settles && !pair.separate.double_settles) {
        pair.recommendation = "prefer the separate static reweigh";
    } else if (pair.partial.transferable_now >= pair.separate.transferable_now &&
               pair.partial.earliest_release <= pair.separate.earliest_release) {
        pair.recommendation = "prefer the partial reweigh";
    } else if (pair.separate.earliest_release < pair.partial.earliest_release) {
        pair.recommendation = "prefer the separate static reweigh";
    } else {
        pair.recommendation = "prefer the partial reweigh";
    }

    std::ostringstream why;
    why << "partial: transfers " << pair.partial.transferable_now << "/" << pair.partial.transferable_total
        << " now, slot finishes at " << num(pair.partial.finish, 3)
        << ", earliest release " << num(pair.partial.earliest_release, 3)
        << "; separate: transfers " << pair.separate.transferable_now << "/" << pair.separate.transferable_total
        << " now (" << pair.separate.transferable_after << " after the slot), slot finishes at "
        << num(pair.separate.finish, 3)
        << ", earliest release " << num(pair.separate.earliest_release, 3);
    pair.rationale = why.str();
    return pair;
}

// ---------------------------------------------------------------------------
// Report assembly
// ---------------------------------------------------------------------------
Report build_report(const Fixtures& fx, bool probe_device, const std::string& root,
                    int drop_sample) {
    Report r;
    r.fx = fx;
    if (probe_device) {
        for (auto& [key, bc] : r.fx.cases) {
            const std::string path = (bc.path.size() > 1 && bc.path[0] == '/')
                                         ? bc.path : root + "/" + bc.path;
            int exit_code = -1;
            std::string out;
            if (run_bench_elf(root + "/devices/bench.elf", path, &exit_code, &out)) {
                bc.observed = true;
                bc.observed_exit = exit_code;
                bc.observed_stdout = out;
            }
        }
    }
    r.samples = merge(r.fx, &r.diagnostics);
    // Missing-evidence mode: mark one sample's worth of evidence absent and let
    // the rest of the pipeline see the hole. The constraint is retained rather
    // than filled by the ticket's conclusion.
    if (drop_sample >= 0) {
        for (auto& s : r.samples) {
            if (s.index == drop_sample) {
                s.present = false;
                s.consistent = false;
            }
        }
        r.diagnostics.push_back("missing-evidence mode: sample " + std::to_string(drop_sample) +
                                " removed; the affected crate keeps a constraint, not a verdict");
    }
    r.occurrences = build_occurrences(r.fx, r.samples);
    r.ledgers = build_ledgers(r.fx, r.occurrences);

    // Attach owners to occurrences (build_ledgers computes them internally, so
    // recompute here for the geometry and enumeration).
    for (auto& o : r.occurrences) o.owners = owners_of(r.fx, o);

    r.space = enumerate(r.occurrences, r.ledgers);
    r.geometry = analyse_geometry(r.fx, r.samples, r.occurrences);
    r.separating = find_separating_choice(r.space);
    r.plan = plan_dispositions(r.fx, r.ledgers, r.space);
    r.timelines = build_timelines(r.fx, r.samples, r.occurrences);

    // Mass bookkeeping. The redundant channels inflate a single weighing, and
    // repeated weighings inflate the per-crate total. Keep them distinct:
    //   * cell_redundancy   -- what summing both cells would add;
    //   * channel_redundancy-- what summing both transmitters would add;
    //   * stale_pad         -- what crediting the previous pad as fresh adds;
    //   * repeated_weighing -- what summing repeated weighings of the same net
    //                          would add over one net per crate.
    double occurrence_total = 0;  // sum of one net per weighing
    std::map<std::string, double> per_crate_net;  // mean of each crate's weighings
    std::map<std::string, std::vector<double>> crate_centers;
    for (const auto& o : r.occurrences) {
        occurrence_total += o.center;
        ++r.occurrence_count;
        const double cell_sum = o.cell_force[0] + o.cell_force[1];
        r.cell_double += cell_sum - o.center;
        for (int idx : o.samples) {
            const auto& s = r.samples[static_cast<std::size_t>(idx)];
            r.channel_double += s.payload_east + (s.stale_east ? Device::kPadOffset : 0.0);
        }
        if (o.has_stale) r.pad_double += std::fabs(o.center - o.stale_center);
        // Credit each occurrence's net to the crate it is exclusive to; for a
        // contested occurrence, credit the earliest-window owner (a deterministic
        // choice) so per-crate means are well defined.
        std::string owner = o.owners.empty() ? std::string() : o.owners.front();
        if (!owner.empty()) crate_centers[owner].push_back(o.center);
    }
    for (const auto& [crate, centers] : crate_centers) {
        double s = 0;
        for (double c : centers) s += c;
        per_crate_net[crate] = s / static_cast<double>(centers.size());
        r.net_once += per_crate_net[crate];
    }
    r.repeat_double = occurrence_total - r.net_once;
    if (r.repeat_double < 0) r.repeat_double = 0;
    return r;
}

// ---------------------------------------------------------------------------
// Serialisation
// ---------------------------------------------------------------------------
std::string to_text(const Report& r) {
    std::ostringstream os;
    os << "handoff audit\n";
    os << "== device replay ==\n";
    for (const auto& [key, bc] : r.fx.cases) {
        os << "case " << key << " (" << bc.path << ") label=" << bc.label
           << " declared=" << bc.declared << " records=" << bc.records.size()
           << " parse=" << (bc.parsed ? "ok" : bc.parse_error) << "\n";
        os << "  model: valid=" << (bc.model_valid ? "yes" : "no") << " exit=" << bc.model_exit
           << " stdout=\"" << bc.model_stdout << "\"\n";
        if (bc.observed) {
            os << "  elf  : exit=" << bc.observed_exit << " stdout=\""
               << trim(bc.observed_stdout) << "\" match="
               << ((bc.observed_exit == bc.model_exit &&
                    trim(bc.observed_stdout) == bc.model_stdout) ? "yes" : "NO") << "\n";
        }
    }
    os << "== merged evidence ==\n";
    os << "samples=" << r.samples.size() << " occurrences=" << r.occurrences.size() << "\n";
    for (const auto& o : r.occurrences) {
        os << "  occ " << o.id << " face=" << (o.face == 0 ? "lower" : "handoff")
           << " t=[" << num(o.from, 3) << "," << num(o.to, 3) << "]"
           << " center=" << num(o.center, 4) << " +-" << num(o.uncertainty, 4)
           << " stale=" << (o.has_stale ? "yes" : "no") << " owners=";
        for (const auto& w : o.owners) os << w << " ";
        os << "\n";
    }
    os << "net_once=" << num(r.net_once, 3)
       << " over " << r.occurrence_count << " weighings\n";
    os << "double-counting avoided: cell_redundancy=" << num(r.cell_double, 3)
       << " channel_redundancy=" << num(r.channel_double, 3)
       << " repeated_weighing=" << num(r.repeat_double, 3)
       << " stale_pad=" << num(r.pad_double, 3) << "\n";
    os << "== ledger ==\n";
    for (const auto& [name, led] : r.ledgers) {
        os << "  " << name << " window=" << range_str(led.window)
           << " voucher=" << range_str(led.voucher)
           << " exclusive=" << led.exclusive.size()
           << " contested=" << led.contested.size()
           << " unqualified=" << led.unqualified.size() << "\n";
    }
    os << "== assignment space ==\n";
    os << "contested=" << r.space.contested_occurrences
       << " partitions=" << r.space.assignments.size()
       << " joint_strict=" << r.space.joint_strict.size()
       << " joint_optimistic=" << r.space.joint_optimistic.size() << "\n";
    for (const auto& [name, hull] : r.space.strict_hull) {
        os << "  " << name << " strict_hull=" << range_str(hull)
           << " optimistic_hull=" << range_str(r.space.optimistic_hull.at(name))
           << " any_strict=" << (r.space.any_strict.at(name) ? "yes" : "no")
           << " any_optimistic=" << (r.space.any_optimistic.at(name) ? "yes" : "no")
           << " all_strict=" << (r.space.all_strict.at(name) ? "yes" : "no") << "\n";
    }
    os << "== geometry ==\n";
    os << "  " << r.geometry.verdict << "; matching_rows=" << r.geometry.matching_rows << "\n";
    os << "  handoff->lower affine fit: scale=" << num(r.geometry.fit.scale, 6)
       << " offset=" << num(r.geometry.fit.offset, 6)
       << " dy=" << num(r.geometry.fit.dy, 4) << " residual=" << num(r.geometry.fit.residual, 6) << "\n";
    for (const auto& b : r.geometry.bands) {
        os << "    occ " << b.occurrence << " face=" << (b.face == 0 ? "lower" : "handoff")
           << " x_face=" << num(b.x_face, 4) << " x_common=" << num(b.x_common, 4)
           << " band=" << range_str(b.band, 4)
           << " degenerate=" << (b.degenerate ? "yes" : "no") << "\n";
    }
    for (const auto& [occ_id, labels] : r.geometry.compatible_labels) {
        os << "    occ " << occ_id << " compatible labels:";
        if (labels.empty()) os << " none";
        for (const auto& l : labels) os << " " << l;
        os << "\n";
    }
    if (!r.geometry.separating_contact.empty())
        os << "  unambiguous contacts: " << r.geometry.separating_contact << "\n";
    if (!r.geometry.separating_setting.empty())
        os << "  separating setting: " << r.geometry.separating_setting << "\n";
    os << "== dispositions ==\n";
    auto dump = [&](const Disposition& d) {
        os << "  mode=" << d.mode << " start=" << num(d.start, 3) << " finish=" << num(d.finish, 3)
           << " available_until=" << num(d.available_until, 3) << " feasible=" << (d.feasible ? "yes" : "no") << "\n";
        os << "    retained=";
        for (const auto& n : d.retained) os << n << " ";
        os << " reweighed=";
        for (const auto& n : d.reweighed) os << n << " ";
        os << "\n    transferable_now=" << d.transferable_now << " after_slot=" << d.transferable_after
           << " total=" << d.transferable_total
           << " earliest_release=" << num(d.earliest_release, 3)
           << " double_settles=" << (d.double_settles ? "yes" : "no") << "\n";
        for (const auto& [n, v] : d.net)
            os << "    net[" << n << "]=" << range_str(v) << " release=" << num(d.release.at(n), 3) << "\n";
        if (!d.retained_scope.empty()) {
            for (const auto& [n, ids] : d.retained_scope) {
                os << "    old_ticket_useful[" << n << "]=";
                if (ids.empty()) { os << "none"; }
                else {
                    os << "occurrences ";
                    for (std::size_t i = 0; i < ids.size(); ++i) os << ids[i] << (i + 1 < ids.size() ? "," : "");
                }
                os << "\n";
            }
        }
        for (const auto& n : d.notes) os << "    note: " << n << "\n";
    };
    dump(r.plan.partial);
    dump(r.plan.separate);
    os << "recommendation: " << r.plan.recommendation << "\n";
    os << "rationale: " << r.plan.rationale << "\n";
    os << "== separating evidence ==\n";
    if (r.separating.found) os << "  " << r.separating.note << "\n";
    else if (!r.space.joint_strict.empty()) os << "  a partition already reconciles every crate strictly\n";
    else os << "  no single contact reassignment separates the crates; the whole shared window is ambiguous\n";
    os << "== timelines ==\n";
    for (const auto& [name, t] : r.timelines) {
        os << "  " << name << " samples=" << t.samples << " occurrences=" << t.occurrences
           << " complete=" << (t.complete ? "yes" : "no");
        for (const auto& g : t.gaps) os << " [" << g << "]";
        os << "\n";
    }
    if (!r.diagnostics.empty()) {
        os << "== diagnostics ==\n";
        for (const auto& d : r.diagnostics) os << "  " << d << "\n";
    }
    return os.str();
}

std::string to_explain(const Report& r) {
    std::ostringstream os;
    os << "explanation\n";
    os << "The ticket hides the per-record tare. Recovered calibration: tare = 30 + 0.4*steady, "
          "except the east channel on records 4,5,8 where a flat 2.3 kg previous-pad offset is used "
          "(the two are exclusive, not additive).\n";
    os << "Each occurrence is one weighing and is counted once (" << num(r.net_once, 3) << " kg over "
       << r.occurrence_count << " weighings). The same physical weight would be repeated by "
       << num(r.cell_double, 3) << " kg (second cell), " << num(r.channel_double, 3)
       << " kg (second transmitter), " << num(r.repeat_double, 3) << " kg (summing repeated weighings), "
       << num(r.pad_double, 3) << " kg (crediting the stale previous pad).\n";
    for (const auto& [name, led] : r.ledgers) {
        os << name << ": voucher " << range_str(led.voucher) << "; strict interval "
           << range_str(r.space.strict_hull.at(name));
        if (r.space.any_strict.at(name)) os << " -> reconciles";
        else os << " -> does NOT reconcile";
        if (r.space.any_optimistic.at(name) && !r.space.any_strict.at(name))
            os << " (only under the optimistic stale-pad reading)";
        os << "\n";
    }
    os << "Separating evidence: " << r.geometry.separating_contact << "\n";
    if (r.separating.found) os << "  " << r.separating.note << "\n";
    os << "Partitions where every crate reconciles strictly: " << r.space.joint_strict.size()
       << "; optimistically: " << r.space.joint_optimistic.size() << ".\n";
    return os.str();
}

std::string to_json(const Report& r) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"device\": {";
    bool first = true;
    for (const auto& [key, bc] : r.fx.cases) {
        if (!first) os << ",";
        first = false;
        os << "\n    \"" << json_escape(key) << "\": {\"path\":\"" << json_escape(bc.path)
           << "\",\"label\":\"" << json_escape(bc.label) << "\",\"records\":" << bc.records.size()
           << ",\"parsed\":" << (bc.parsed ? "true" : "false")
           << ",\"model_exit\":" << bc.model_exit
           << ",\"model_stdout\":\"" << json_escape(bc.model_stdout) << "\""
           << ",\"observed\":" << (bc.observed ? "true" : "false")
           << ",\"observed_exit\":" << bc.observed_exit
           << ",\"observed_stdout\":\"" << json_escape(trim(bc.observed_stdout)) << "\""
           << ",\"matches\":" << ((bc.observed && bc.observed_exit == bc.model_exit &&
                                    trim(bc.observed_stdout) == bc.model_stdout) ? "true" : "false")
           << "}";
    }
    os << "\n  },\n";
    os << "  \"samples\": [";
    for (std::size_t i = 0; i < r.samples.size(); ++i) {
        const auto& s = r.samples[i];
        os << (i ? "," : "") << "\n    {\"index\":" << s.index << ",\"elapsed\":" << num(s.elapsed)
           << ",\"contact\":" << s.contact << ",\"face\":" << s.face << ",\"receiver\":" << s.receiver
           << ",\"payload_west\":" << num(s.payload_west) << ",\"payload_east\":" << num(s.payload_east)
           << ",\"stale_east\":" << (s.stale_east ? "true" : "false")
           << ",\"present\":" << (s.present ? "true" : "false") << "}";
    }
    os << "\n  ],\n";
    os << "  \"occurrences\": [";
    for (std::size_t i = 0; i < r.occurrences.size(); ++i) {
        const auto& o = r.occurrences[i];
        os << (i ? "," : "") << "\n    {\"id\":" << o.id << ",\"face\":" << o.face
           << ",\"from\":" << num(o.from) << ",\"to\":" << num(o.to)
           << ",\"center\":" << num(o.center) << ",\"uncertainty\":" << num(o.uncertainty)
           << ",\"has_stale\":" << (o.has_stale ? "true" : "false")
           << ",\"owners\":[";
        for (std::size_t k = 0; k < o.owners.size(); ++k)
            os << "\"" << json_escape(o.owners[k]) << "\"" << (k + 1 < o.owners.size() ? "," : "");
        os << "]}";
    }
    os << "\n  ],\n";
    os << "  \"ledger\": {";
    first = true;
    for (const auto& [name, led] : r.ledgers) {
        if (!first) os << ",";
        first = false;
        os << "\n    \"" << json_escape(name) << "\": {\"window\":" << range_str(led.window)
           << ",\"voucher\":" << range_str(led.voucher)
           << ",\"exclusive\":" << led.exclusive.size()
           << ",\"contested\":" << led.contested.size()
           << ",\"unqualified\":" << led.unqualified.size() << "}";
    }
    os << "\n  },\n";
    os << "  \"assignment_space\": {\"contested\":" << r.space.contested_occurrences
       << ",\"partitions\":" << r.space.assignments.size()
       << ",\"joint_strict\":" << r.space.joint_strict.size()
       << ",\"joint_optimistic\":" << r.space.joint_optimistic.size() << ",\"crates\":{";
    first = true;
    for (const auto& [name, hull] : r.space.strict_hull) {
        if (!first) os << ",";
        first = false;
        os << "\n    \"" << json_escape(name) << "\": {\"strict_hull\":" << range_str(hull)
           << ",\"optimistic_hull\":" << range_str(r.space.optimistic_hull.at(name))
           << ",\"any_strict\":" << (r.space.any_strict.at(name) ? "true" : "false")
           << ",\"any_optimistic\":" << (r.space.any_optimistic.at(name) ? "true" : "false")
           << ",\"all_strict\":" << (r.space.all_strict.at(name) ? "true" : "false") << "}";
    }
    os << "\n  }},\n";
    os << "  \"geometry\": {\"verdict\":\"" << json_escape(r.geometry.verdict)
       << "\",\"separating_contact\":\"" << json_escape(r.geometry.separating_contact) << "\"},\n";
    os << "  \"separating\": {\"found\":" << (r.separating.found ? "true" : "false")
       << ",\"occurrence\":" << r.separating.occurrence
       << ",\"from\":\"" << json_escape(r.separating.from_crate)
       << "\",\"to\":\"" << json_escape(r.separating.to_crate)
       << "\",\"note\":\"" << json_escape(r.separating.note) << "\"},\n";
    os << "  \"dispositions\": {\"partial\":" << [&] {
        std::ostringstream d;
        d << "{\"start\":" << num(r.plan.partial.start, 3) << ",\"finish\":" << num(r.plan.partial.finish, 3)
          << ",\"feasible\":" << (r.plan.partial.feasible ? "true" : "false")
          << ",\"transferable_now\":" << r.plan.partial.transferable_now
          << ",\"transferable_after\":" << r.plan.partial.transferable_after << ",\"transferable_total\":" << r.plan.partial.transferable_total
          << ",\"earliest_release\":" << num(r.plan.partial.earliest_release, 3)
          << ",\"double_settles\":" << (r.plan.partial.double_settles ? "true" : "false")
          << ",\"net\":{";
        bool f = true;
        for (const auto& [n, v] : r.plan.partial.net) {
            if (!f) d << ","; f = false;
            d << "\"" << json_escape(n) << "\":" << range_str(v);
        }
        d << "}}";
        return d.str();
    }() << ",\"separate\":" << [&] {
        std::ostringstream d;
        d << "{\"start\":" << num(r.plan.separate.start, 3) << ",\"finish\":" << num(r.plan.separate.finish, 3)
          << ",\"feasible\":" << (r.plan.separate.feasible ? "true" : "false")
          << ",\"transferable_now\":" << r.plan.separate.transferable_now
          << ",\"transferable_after\":" << r.plan.separate.transferable_after << ",\"transferable_total\":" << r.plan.separate.transferable_total
          << ",\"earliest_release\":" << num(r.plan.separate.earliest_release, 3)
          << ",\"double_settles\":" << (r.plan.separate.double_settles ? "true" : "false")
          << ",\"net\":{";
        bool f = true;
        for (const auto& [n, v] : r.plan.separate.net) {
            if (!f) d << ","; f = false;
            d << "\"" << json_escape(n) << "\":" << range_str(v);
        }
        d << "}}";
        return d.str();
    }() << ",\"recommendation\":\"" << json_escape(r.plan.recommendation)
       << "\",\"rationale\":\"" << json_escape(r.plan.rationale) << "\"},\n";
    os << "  \"retained_scope\": {\"partial\":{";
    {
        bool f = true;
        for (const auto& [n, ids] : r.plan.partial.retained_scope) {
            if (!f) os << ","; f = false;
            os << "\"" << json_escape(n) << "\":[";
            for (std::size_t i = 0; i < ids.size(); ++i) os << ids[i] << (i + 1 < ids.size() ? "," : "");
            os << "]";
        }
    }
    os << "}},\n";
    os << "  \"timelines\": {";
    first = true;
    for (const auto& [name, t] : r.timelines) {
        if (!first) os << ",";
        first = false;
        os << "\n    \"" << json_escape(name) << "\": {\"samples\":" << t.samples
           << ",\"occurrences\":" << t.occurrences
           << ",\"complete\":" << (t.complete ? "true" : "false");
        os << "}";
    }
    os << "\n  },\n";
    os << "  \"mass\": {\"net_once\":" << num(r.net_once, 3)
       << ",\"weighings\":" << r.occurrence_count
       << ",\"cell_redundancy\":" << num(r.cell_double, 3)
       << ",\"channel_redundancy\":" << num(r.channel_double, 3)
       << ",\"repeated_weighing\":" << num(r.repeat_double, 3)
       << ",\"stale_pad\":" << num(r.pad_double, 3) << "},\n";
    os << "  \"diagnostics\": [";
    for (std::size_t i = 0; i < r.diagnostics.size(); ++i)
        os << (i ? "," : "") << "\"" << json_escape(r.diagnostics[i]) << "\"";
    os << "]\n}\n";
    return os.str();
}

std::string fingerprint(const Report& r) {
    auto mix = [](std::uint64_t& h, const std::string& s) {
        for (char raw : s) {
            const auto c = static_cast<unsigned char>(raw);
            h ^= c; h *= 1099511628211ULL;
        }
        h ^= 0x1f; h *= 1099511628211ULL;
    };
    std::uint64_t h = 1469598103934665603ULL;
    for (const auto& [key, bc] : r.fx.cases) {
        mix(h, key);
        mix(h, bc.model_stdout);
        mix(h, std::to_string(bc.model_exit));
        mix(h, bc.observed_stdout);
        mix(h, std::to_string(bc.observed_exit));
    }
    for (const auto& s : r.samples)
        mix(h, num(s.payload_west, 8) + "/" + num(s.payload_east, 8) + "/" + (s.present ? "1" : "0"));
    for (const auto& o : r.occurrences)
        mix(h, std::to_string(o.id) + ":" + range_str(o.payload, 8));
    for (const auto& [name, hull] : r.space.strict_hull)
        mix(h, name + "=" + range_str(hull, 8) + "/" + range_str(r.space.optimistic_hull.at(name), 8));
    for (const auto& [name, v] : r.plan.partial.net) mix(h, "p" + name + range_str(v, 8));
    for (const auto& [name, v] : r.plan.separate.net) mix(h, "s" + name + range_str(v, 8));
    mix(h, num(r.plan.partial.finish, 8));
    mix(h, num(r.plan.separate.finish, 8));
    for (const auto& [name, ids] : r.plan.partial.retained_scope) {
        std::string s = name;
        for (int id : ids) s += "," + std::to_string(id);
        mix(h, s);
    }
    mix(h, std::to_string(r.separating.occurrence) + r.separating.note);
    mix(h, num(r.net_once, 8) + "/" + num(r.repeat_double, 8));
    std::ostringstream os;
    os << std::hex << std::setw(16) << std::setfill('0') << h;
    return os.str();
}

std::string num(double v, int digits) {
    if (std::fabs(v) < 5e-13) v = 0.0;
    std::ostringstream os;
    os << std::fixed << std::setprecision(digits) << v;
    return os.str();
}

}  // namespace handoff
