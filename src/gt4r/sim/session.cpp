#include "gt4r/sim/session.h"
#include "gt4r/sim/program_prologue.h"

#include "sim/exact/course_ground.h"

#include "gt4r/sim/convert.h"
#include "gt4r/sim/rules_hybrid.h"
#include "gt4r/sim/rules_speeds.h"
#include "gt4r/sim/rules_wheels.h"
#include "gt4r/sim/rules_build.h"
#include "gt4r/sim/rules_start.h"

#include "base/ee_math.h"
#include "gt4r/disc/disc.h"
#include "gt4r/formats/course/course_file.h"
#include "gt4r/formats/course/runway_gtrw.h"
#include "gt4r/sim/exact_bridge.h"
#include "sim/exact/build_math.h"
#include "sim/exact/car_fields.h"
#include "sim/exact/race_flow.h"
#include "sim/exact/race_inputs.h"
#include "sim/exact/start.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace gt4r::sim {

namespace ex = gt3r::sim::exact;
using gt3r::ee::F;

namespace {

const F k0 = F::raw(0), kHalf = F::raw(0x3F000000);
const F kPi = F::raw(0x40490FDB);
const F kNoGround = F::raw(0xFF7FFFFF); // the query's height when nothing is under the point

// The record's frame (x, y, z up) from the course's (x, y up, z): (x, -z, y), and back.
Vec3 to_course(const ex::Vec3& v) { return {v.x.host(), v.z.host(), -v.y.host()}; }

// A surface is loose (the spec's tire block class 1: 2 .. 5 and 13 .. 15).
bool loose_surface(int s) { return (s >= 2 && s <= 5) || (s >= 13 && s <= 15); }

// The road's answer into a wheel's ground record (0x3956F8): the surface as its row of the core's tables, +0x0C the
// triangle and its cluster (cluster << 16 | triangle: wheel 0's is the collision step's hint). A miss only sets +0x30.
// The record keeps the triangle's material byte (+0x31) and the wheel's surface is the 24-row index (0x3F4E40, as 0x369888
// sets wheel +0x89).
void fill(ex::Ground& g, bool hit, const GroundHit& h) {
    if (!hit) {
        g.miss = 1;
        return;
    }
    g.miss = 0;
    g.height = F(h.point.y);
    g.attr_a = F(h.attr_a), g.attr_b = F(h.attr_b);
    g.normal = {F(h.normal.x), F(h.normal.y), F(h.normal.z)}, g.plane_d = F(h.plane_d);
    g.seg = s32(u32(u16(s16(h.cluster))) << 16 | u32(u16(h.triangle)));
    g.material = h.material;
    g.x32 = 0;
    g.flags = u8(h.flags & 1); // the pit lane; the wet variant is in the surface already
}

// 0x344458: a record whose normal is too steep (y below 0.5) reads as level (its plane kept). (SCPS-17001 v1.05's 0x33EC60
// keeps every normal as the query gives it.)
void level_steep(ex::Ground& g) {
    if (g.normal.y < F::raw(0x3F000000)) g.normal = {F(), F::raw(0x3F800000), F()};
}

} // namespace

Session::~Session() = default;

std::unique_ptr<Session> Session::open(Disc& disc, const std::string& course, std::span<const std::string> cars) {
    gt3r::Volume* vol = &disc.volume();
    db::SpecDb db(
        [vol](const std::string& path) -> std::optional<Bytes> {
            const gt3r::Volume::Entry* e = vol->find(path);
            return e ? std::optional<Bytes>(vol->read(*e)) : std::nullopt;
        },
        [vol](const std::string& dir) { return vol->list_dir(dir); }, "american");
    const gt3r::Volume::Entry* file = vol->find("crs/" + course);
    if (!file) throw std::runtime_error("session: no course " + course);
    const Bytes data = vol->read(*file);
    if (!course::CourseFile::looks_like_course(data)) throw std::runtime_error("session: " + course + " is not a course");
    const course::CourseFile parsed = course::CourseFile::parse(data);
    std::optional<course::Runway> road = course::course_road(parsed, data); // (RNW4, or Prologue's GTRW)
    if (!road) throw std::runtime_error("session: the course " + course + " has no road");
    const Program program = Program::load(disc);
    std::vector<Entry> entries(cars.size());
    for (size_t i = 0; i < cars.size(); ++i)
        if (!stock_car(db, program, cars[i], entries[i].equipment)) throw std::runtime_error("session: no car " + cars[i]);
    return std::make_unique<Session>(db, program, std::make_shared<const course::Runway>(std::move(*road)), entries, course_row(db, course));
}

std::optional<CourseRow> course_row(db::SpecDb& db, const std::string& course) {
    const db::Table* t = db.table("COURSE");
    const db::Labels* l = db.labels("COURSE");
    const std::optional<u32> id = t && l ? l->id(course) : std::nullopt;
    if (!id) return std::nullopt;
    const ByteSpan row = t->row(*id);
    if (row.size() < 0x11) return std::nullopt;
    CourseRow r;
    r.kind = row[0x10] == 0xFF ? 0 : row[0x10];
    if (row.size() > 0x12) r.road = row[0x12];
    return r;
}

Session::Session(db::SpecDb& db, const Program& program, std::shared_ptr<const course::Runway> road, std::span<const Entry> entries,
                 std::optional<CourseRow> course, const Options* options)
    : road_(std::move(road)) {
    if (!road_) throw std::runtime_error("session: no road");
    if (entries.empty()) throw std::runtime_error("session: no cars");
    ground_ = std::make_shared<RoadGround>(*road_);
    // (never the shared engine's rules or tables: a program neither Gran Turismo 4's nor a placed Prologue build races nothing)
    if (!program.known() && !PrologueProgram::locate(program).recognized())
        throw std::runtime_error("session: " + program.issue() + "; this release is not supported yet");
    if (!program.known()) notes_.push_back(program.issue()); // (Prologue's: none of the shared engine's, exact_bridge.h core_program)
    data_ = std::make_shared<ex::ProgramData>(core_program(program));
    japan_ = program.known() && program.release() == Release::Japan;
    simplified_chinese_ = program.known() && program.release() == Release::SimplifiedChinese;

    // The start places that stand on the road, each at the road's height.
    std::vector<course::Runway::Place> places;
    GroundHit start;
    for (course::Runway::Place at : road_->grid) {
        GroundHit h;
        if (!ground_->at_place(at.pos, h)) continue;
        if (places.empty()) start = h;
        at.pos.y = h.point.y;
        places.push_back(at);
    }
    if (places.empty()) throw std::runtime_error("session: no start place is on the road");
    course_kind_ = course ? course->kind : loose_surface(surface_index(start.material, start.flags)) ? 2 : 0;
    course_road_ = course ? course->road : 0;
    loose_ = u8(course_kind_ - 2) < 2;
    const u8 category = loose_ ? 2 : 0;
    const ex::RaceConfig config{};
    race_ = ex::race_inputs(*data_, ex::Conductor::SinglePlayer, config, false, category);
    rng_.init(gt3r::Vu0Random::kRunSeed);

    cars_.resize(entries.size());
    extra_.resize(entries.size());
    gx_.resize(entries.size());
    layouts_.resize(entries.size());
    speed_tables_.resize(entries.size());
    gt4_ready_ = program.known();
    gt4_rules_ = gt4_ready_;
    if (gt4_ready_) tables_ = rules::tables(program, race_.statics), tables_.pad = rules::pad_tables(program, course_road_);
    // (the active steering aims along the driving line, 0x4649F0 on the computer drivers' line object: it runs for a car only
    // while its caller gives the line's heading, set_line_heading)
    active_on_ = tables_.pad.active_on;
    line_heading_.assign(entries.size(), std::nullopt), hold_heading_.assign(entries.size(), std::nullopt);
    if (!gt4_ready_) { // Prologue's own step (rules_prologue.h)
        prologue::Tables t = prologue::tables(program);
        if (!t.found) throw std::runtime_error("session: Prologue's tables are not in this build; this release is not supported yet");
        if (!road_->gtrw) throw std::runtime_error("session: a Prologue race needs its course's GTRW road");
        prologue_ = t, prologue_cars_.resize(entries.size()), prologue_feel_.resize(entries.size());
        if (prologue_ && road_->gtrw) course_ground_ = std::make_unique<ex::CourseGround>(*road_->gtrw), course_query_ = std::make_unique<ex::CourseQuery>(*road_->gtrw);
        // (the rule block's class grips and wear: a single race's wear on; a lesson's conductor has it off, and no row of the disc has any)
        if (prologue_) prologue::race_inputs(race_, *prologue_), prologue::race_rules(race_, *prologue_, options ? options->rules.data() : nullptr, true),
                       prologue_aids_ = prologue::aid_tables(program), prologue_step_ = prologue::step_tables(program), prologue_feel_tables_ = prologue::feel_tables(program, race_.sound_scales),
                       prologue_slide_ = prologue::slide_tables(program), prologue_force_ = prologue::force_tables(program, prologue_->controls);
    }
    // What the aids read of the race: the course's category (0x34C998: dirt 1, snow 2), no speed caps, the lap.
    aid_race_.course_kind = course_kind_ == 2 ? 1 : course_kind_ == 3 ? 2 : 0;
    aid_race_.lap_length = F(road_->length);
    if (gt4_ready_) tables_.bumps = rules::bump_tables(program, aid_race_.course_kind);
    driver_aids_.assign(entries.size(), std::nullopt);
    mail_.assign(entries.size(), {});
    if (gt4_ready_) mood_tables_ = rules::mood_tables(program);
    start_tables_ = rules::start_tables(program);
    start_counters_.assign(entries.size(), 0);
    // A rolling start's pace (0x3F7880 while a car is held in it): the race's speed (the rule block's +0x6E, km/h), without one
    // the license's (+0x4E), else the place's own: the entry's.
    pace_kmh_.clear();
    for (const Entry& e : entries) pace_kmh_.push_back(e.line_start ? u8(e.line_start->kind == 3 ? 0 : e.line_start->speed) // (a free run's run-up has no pace: vf28 clears K +0xF886 for a run alone)
                                         : u8(std::lround(std::clamp(e.start_speed * 3.6f, 0.0f, 255.0f))));
    driver_grip_.assign(entries.size(), std::nullopt);
    specs_.resize(entries.size());
    equipment_.resize(entries.size()), blocks_.resize(entries.size());
    states_.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        equipment_[i] = e.equipment;
        build_spec(db, program, e.equipment, course_kind_, specs_[i]);
        const u8 assist = gt4_ready_ ? aid_switches(specs_[i], program, e.asm_on, e.tcs_on, e.wheel_aid, loose_) : 0;
        if (specs_[i].weight_kg() <= 0 || specs_[i].b(0xBF) == 0) throw std::runtime_error("session: a car without a chassis or an engine");
        ex::Spec spec;
        core_spec(specs_[i], spec);
        if (!e.asm_on) spec[0x109] = 0;
        if (!e.tcs_on) spec[0x110] = 0;
        ex::Car& c = cars_[i];
        c = ex::Car{};
        // (the program's C library and constants: 2002 Tokyo-Geneva's, rules::behaviour(); the engine's own build otherwise)
        c.behaviour = rules::behaviour();
        c.index = u8(i);
        c.control = 0, c.driver_kind = 0, c.ghost = 0;
        c.wheel_type = prologue_ ? 1 : 0; // (Prologue's: the entry's +0x3FB4 plus 1)
        if (gt4_ready_) { // the parameter block from the spec, as the car's set-up makes it (Gran Turismo 4's converter)
            Record r;
            r.car = c;
            ConvertIn ci;
            std::array<u8, 0x20> condition{};
            if (e.condition) condition = *e.condition;
            else condition[0x14] = 1;
            ci.condition = condition.data();
            ci.control = e.control;
            if (options) ci.rules = options->rules;
            build_record(specs_[i], program, tables_, ci, r, &blocks_[i]);
            {
                std::array<u32, 8> w;
                std::memcpy(w.data(), condition.data(), condition.size()); // (into F + 0x5D8)
                c.odometer = decltype(c.odometer)(w[0]), c.engine_wear = F::raw(w[1]), c.oil = F::raw(w[2]), c.dirt = F::raw(w[3]);
                for (size_t k = 0; k < 4; ++k) c.x408[k] = w[4 + k];
            }
            r.x.aids.assist = e.control < 2 ? assist : 0; // (the entry's aid switches, already in the spec; a computer's car has none here)
            c.p = r.car.p;
            // The fuel and the nitrous at the start (0x354AF8; the race's fuel rule, the rule block's +0x4C: Entry::fuel).
            rules::fuel_start(c, r.x.drive.fuel, e.fuel ? 1 : 0, program.b(0x620E24), r.x.chassis.mass, r.x.body.sprung_mass);
            r.x.aids.fuel = r.x.drive.fuel.fuel, r.x.aids.fuel_capacity = r.x.drive.fuel.capacity;
            rules::step_params(specs_[i], r); // (the step's own routines' words of the parameter block)
            gx_[i] = r.x;
            layouts_[i] = r.layout;
            speed_tables_[i] = rules::speed_tables(program, r.x.steer.lean_row);
        } else { // Prologue's own spec and converter (rules_prologue.h build_car)
            prologue::Block block{};
            prologue::ConvertIn ci;
            ci.control = s32(e.control);
            if (options) std::copy_n(options->rules.begin(), ci.rules.size(), ci.rules.begin());
            prologue_cars_[i] = prologue::build_car(db, specs_[i], e.equipment, loose_ ? 2 : 0, e.asm_on, e.tcs_on, *prologue_,
                                                    0x01000000u + 0x2000u * u32(i) + ex::kParams, c, &block, ci);
            speed_tables_[i] = prologue::speed_tables(program, block[0x33]); // (feel_prologue.h)
        }
        c.pedal_style = e.pedal_style >= 0 ? u8(e.pedal_style) : e.automatic ? 0 : 1;
        // The start place: the entry's, or one further back along the first place's line when the grid is shorter;
        // a rolling start's on the road's middle at its distance along the course (❓ the program's on the course's
        // driving line there, 0x34C5E0 through the line object 0x46ADE8: the session has no line). The start's kind
        // (the conductor's virtual +0xF0): 0 the grid, 1 a rolling start at or past the line, 2 before it.
        const int want = e.grid_place >= 0 ? e.grid_place : int(i);
        course::Runway::Place at = places[size_t(want) % places.size()];
        int kind = e.grid_kind;
        if (e.place) {
            at = *e.place; // (the section's own start place: a plain grid start)
            GroundHit h;
            if (!gt4_rules_ && ground_->at_place(at.pos, h)) at.pos.y = h.point.y;
        } else if (!std::isnan(e.start_distance) && road_->length > 0) {
            kind = e.start_distance < 0 ? 2 : 1;
            float v = std::fmod(e.start_distance, road_->length);
            if (v < 0) v += road_->length;
            Vec3 point, dir, middle;
            ground_->middle_at(v, point, dir);
            if (ground_->road_middle(v, start.material, point, middle)) point = middle;
            at.pos = point, at.heading = std::atan2(dir.x, dir.z);
            GroundHit h;
            if (ground_->at_place(at.pos, h)) at.pos.y = h.point.y;
        } else if (gt4_rules_ && size_t(want) < road_->grid.size()) {
            at = road_->grid[size_t(want)]; // (the place as the road has it: the set-up's query finds the road from 5 m above)
        } else if (size_t(want) >= places.size()) {
            at = places[0];
            const float back = 8.0f * float(want);
            at.pos.x -= std::sin(at.heading) * back, at.pos.z -= std::cos(at.heading) * back;
            GroundHit h;
            if (ground_->at_place(at.pos, h)) at.pos.y = h.point.y;
        }
        if (prologue_ && kind == 0 && !e.place && !road_->grid.empty()) at.heading = road_->grid[0].heading; // (0x3B6D5C: every car the first place's)
        if (e.line_start) at.pos = {e.line_start->x.host(), e.line_start->z.host(), -e.line_start->y.host()}, at.heading = (e.line_start->heading - kPi).host();
        if (gt4_rules_) setup(i, at, kind, e.start_speed, e.fuel, e.line_start ? &*e.line_start : nullptr, e.control, e.driver, e.line_start ? e.line_start->open_throttle : e.open_throttle);
        else place(i, at, !e.line_start, e.line_start ? e.line_start->hint : -1, e.line_start ? &e.line_start->heading : nullptr);
        publish(i);
    }
    // The collision bodies (0x45B978: an octagon from the body's extents, the mass and the yaw inertia).
    walls_ = std::make_shared<collide::Walls>(*road_, *ground_);
    bodies_.resize(cars_.size());
    body_cars_.resize(cars_.size());
    for (size_t i = 0; i < cars_.size(); ++i) {
        const ex::Params& p = cars_[i].p;
        collide::build(bodies_[i], int(i), p.body_front, p.body_rear, p.body_width, p.mass, p.yaw_inertia);
    }
    collide::pair_tables(bodies_);
    if (prologue_ && road_->gtrw) prologue_collide_ = std::make_unique<prologue::Collision>(*road_->gtrw, cars_); // (Prologue's: Gran Turismo 3's step)
    // A standing start: the last two seconds of the race's countdown before the session's time 0, the cars held
    // (F + 0x4BC) while the engines idle and the bodies settle on their springs (the original's countdown runs
    // longer, through the opening shot and the count: a caller adds its own with hold_once or set_countdown). A
    // rolling start goes at once, the cars moving from the set-up (0x363868).
    bool moving = false;
    for (const Entry& e : entries) moving = moving || e.start_speed > 0 || (e.line_start && e.line_start->speed > 0);
    if (!moving && !skip_hold)
        for (int i = 0, n = options ? options->hold_steps : kHoldSteps; i < n; ++i) hold_once({});
    if (prologue_) // (Prologue's moving start after the hold, 0x3C9108)
        for (size_t i = 0; i < cars_.size(); ++i) {
            const Entry::LineStart* line = entries[i].line_start ? &*entries[i].line_start : nullptr;
            if (prologue_ && line) { // (0x3C93A0: kinds 2 .. 4 driven by their driver until the line, 0x3B3FD0; the moving start 0x3C9108)
                ex::Car& c = cars_[i];
                if (line->kind >= 2 && line->kind <= 4 && entries[i].control == 0) c.driver_kind = 1, c.shift_lockout = 12;
                if (line->speed > 0) {
                    c.ai.mode = !line->open_throttle || line->open_throttle(c.f3e4) ? 0 : 1;
                    prologue::moving_start(c, prologue_cars_[i], gt3r::ee::int_to_f(line->speed) * F::raw(0x3E8E38E3));
                }
                prologue::part_start(c, prologue_cars_[i], prologue_feel_[i]); // (0x3B1BD0)
                prologue::hybrid_start(c, prologue_cars_[i]);                  // (0x3CC0B8)
                publish(i);
                continue;
            }
            if (!(entries[i].start_speed > 0)) continue;
            prologue::moving_start(cars_[i], prologue_cars_[i], gt3r::ee::int_to_f(s32(std::lround(entries[i].start_speed * 3.6f))) * F::raw(0x3E8E38E3)); // (the rule's km/h)
            if (entries[i].control == 0) cars_[i].driver_kind = 1;
            publish(i);
        }
}

rules::PoseHooks Session::pose_hooks() {
    rules::PoseHooks h;
    h.query = [this](ex::Ground& g) -> u8 { // 0x395760: from 5 m above the point
        GroundHit hit;
        const F at[3] = {g.x, g.h + F::raw(0x40A00000), g.z};
        const bool found = ground_->query(at, hit);
        fill(g, found, hit);
        return found ? u8(surface_index(hit.material, hit.flags)) : 0;
    };
    h.soft = [this](const ex::Ground& g) { return tables_.bumps.soft[size_t(g.material & 31)] != 0; };
    h.distance = [this](const ex::Car& c) {
        if (!prologue_) { // (the conductor's virtual +0x108, 0x3955E8, as at each step's end)
            const F at[3] = {c.pos.x, c.pos.z, -c.pos.y};
            return ground_->course_distance(at, c.road_seg);
        }
        float v = 0;
        return ground_->distance_along(to_course(c.pos), v) ? F(v) : F();
    };
    return h;
}

// Gran Turismo 4's set-up of a car on its start place (0x363B10 from the converter on, rules::car_setup).
void Session::setup(size_t i, const course::Runway::Place& at, int kind, float speed, bool fuel, const Entry::LineStart* line, gt3r::s8 control, u8 driver,
                    const std::function<bool(F)>& open_throttle) {
    ex::Car& c = cars_[i];
    rules::SetupArgs a;
    a.index = int(i);
    a.control = control;
    a.entry_driver = driver;
    a.pedal_style = c.pedal_style;
    a.start_kind = kind;
    a.fuel_rule = fuel ? 1 : 0; // (the rule block's +0x4C)
    a.speed = gt3r::ee::int_to_f(s32(std::lround(speed * 3.6f)));
    a.hint = -1;
    // The place in the record's frame (x, y, z up); the car faces the place's heading turned half a turn.
    a.x = F(at.pos.x), a.y = F(-at.pos.z), a.z = F(at.pos.y);
    a.heading = F(at.heading) + F::raw(0x40490FDA); // (0x395228)
    if (line) { // (on its driving line)
        a.start_kind = line->kind, a.speed = gt3r::ee::int_to_f(line->speed), a.hint = line->hint, a.start_mark = line->mark;
        a.x = line->x, a.y = line->y, a.z = line->z, a.heading = line->heading;
    }
    rules::SetupHooks h;
    h.pose = pose_hooks();
    if (open_throttle) h.open_throttle = [&c, &open_throttle] { return open_throttle(c.f3e4); };
    rules::car_setup(c, gx_[i], layouts_[i], start_tables_, tables_.wear, a, h);
    rules::view_start(c, gx_[i].feel.view); // (0x3455F0's part outside the record)
    if (line ? line->speed > 0 : speed > 0) gx_[i].speeds.speedo = c.speed; // (the meter's speed as the moving start leaves it)
    // (the session's own ground records: the kinds and materials publish reads)
    for (size_t w = 0; w < 4; ++w) extra_[i].kinds[w] = c.g[w].miss ? 0 : c.g[w].flags, extra_[i].materials[w] = c.g[w].miss ? 0 : c.g[w].material;
    c.x16d1 = 1;
    c.dist_total = k0;
    rules::save_previous(c, layouts_[i]);
    { // (0x344040, after 0x343ED0 as the conductor's start, 0x34D490, runs them for each car)
        const rules::SpeedTables& k = speed_tables_[i];
        rules::wheel_spin(c, gx_[i].feel.anim, layouts_[i], k.special_x10, gx_[i].wear.category, gx_[i].body.in_line_x65c, k.throttle_share, k.brake_share);
    }
}

void Session::set_crossings(size_t car, int n) {
    if (car < cars_.size()) cars_[car].laps = decltype(cars_[car].laps)(n), crossings_set_ = true;
}

int Session::crossings(size_t car) const {
    if (car >= cars_.size()) return 0;
    return crossings_set_ ? int(cars_[car].laps) : std::max(0, states_[car].lap + 1);
}

bool Session::crossings_change(size_t car, int n) const {
    return car < cars_.size() && (!crossings_set_ || cars_[car].laps != decltype(cars_[car].laps)(n));
}

bool Session::rank_change(size_t car, int place) const { return car < cars_.size() && cars_[car].rank != gt3r::s8(place); }

bool Session::rolling_counts(size_t car) const {
    return car < cars_.size() && gt4_rules_ && !prologue_ && gx_[car].start.rolling_steps > 0;
}

void Session::set_rank(size_t car, int place) {
    if (car < cars_.size()) cars_[car].rank = gt3r::s8(place);
}

void Session::release_start(int car) {
    if (car < 0 || size_t(car) >= cars_.size()) return;
    if (prologue_) {
        cars_[size_t(car)].driver_kind = 0;
        publish(size_t(car));
        return;
    }
    // (the session has no line object: the driver's line change is taken as made)
    rules::release(cars_[size_t(car)], gx_[size_t(car)], true);
    states_[size_t(car)].rolling = cars_[size_t(car)].driver_kind == 1; // (not published again: the step's change along the course stays)
}

bool Session::count_rolling(size_t car) {
    if (car >= cars_.size() || !gt4_rules_ || prologue_) return false;
    u16& left = gx_[car].start.rolling_steps;
    return left > 0 && --left == 0;
}

void Session::place_standing(size_t car, F x, F y, F z, F heading) {
    if (car >= cars_.size() || !gt4_rules_) return;
    ex::Car& c = cars_[car];
    sim::Extra& g = gx_[car];
    rules::pose(c, g, layouts_[car], start_tables_, pose_hooks(), c.road_seg, x, y, z, heading);
    rules::clear_view_lags(c);
    rules::view_start(c, g.feel.view);
    rules::standing_start(c, g, layouts_[car]);
    hold_heading_[car] = heading;
    for (size_t w = 0; w < 4; ++w) extra_[car].kinds[w] = c.g[w].miss ? 0 : c.g[w].flags, extra_[car].materials[w] = c.g[w].miss ? 0 : c.g[w].material;
    publish(car);
}

void Session::load_moment(size_t i, const ex::Car& c, const sim::Extra& x) {
    if (i >= cars_.size()) return;
    cars_[i] = c, gx_[i] = x;
    start_counters_[i] = 0;
    extra_[i].has_v = false;
    if (i < bodies_.size()) {
        bodies_[i].have_points = 0;
        for (collide::Point& q : bodies_[i].p) q.flags = 0;
        for (size_t j = 0; j < bodies_.size(); ++j)
            if (j != i)
                for (collide::Point& q : bodies_[j].p)
                    if ((q.flags & 2) && q.other == int(i)) q.flags &= ~2u;
    }
    publish(i);
    states_[i].lap = 0;
    gx_[i].near.course_rate = x.near.course_rate;
}

void Session::stop_in_box(size_t car, F heading) {
    if (car >= cars_.size() || !gt4_rules_) return;
    rules::standing_start(cars_[car], gx_[car], layouts_[car]);
    hold_heading_[car] = heading;
}

void Session::face(size_t car, F heading) {
    if (car >= cars_.size() || !gt4_rules_) return;
    cars_[car].heading = heading;
    rules::body_axes(cars_[car]);
}

std::array<u8, 0x20> Session::condition(size_t i) const {
    std::array<u8, 0x20> b{};
    if (i >= cars_.size()) return b;
    const ex::Car& c = cars_[i];
    const std::array<u32, 8> w{u32(c.odometer), c.engine_wear.bits, c.oil.bits, c.dirt.bits, c.x408[0], c.x408[1], c.x408[2], c.x408[3]};
    std::memcpy(b.data(), w.data(), b.size());
    return b;
}

void Session::set_start_delay(size_t car, u32 steps) {
    if (car < start_counters_.size()) start_counters_[car] = steps;
}

void Session::set_pit_hold(size_t car, u16 steps) {
    if (car >= cars_.size() || posed(car)) return;
    cars_[car].hold = steps;
    if (pit_by_caller_.size() < cars_.size()) pit_by_caller_.resize(cars_.size(), 0);
    pit_by_caller_[car] = 1;
}

void Session::set_wear_rules(const u8* rule_block, bool second_on, const Program& program) {
    const auto b = rules::wear_rules_block(rule_block, second_on, program);
    tables_.wear = rules::wear_rules(b.data());
    if (steps_ == 0 && gt4_ready_) // (before the start: the cars' set-up fits new tires by the rules, 0x362E58)
        for (size_t i = 0; i < cars_.size(); ++i)
            for (int w = 0; w < 4; ++w) rules::new_tire(cars_[i], gx_[i].wear, w, tables_.wear);
}

void Session::set_fuel(size_t i, gt3r::ee::F liters) {
    if (i >= cars_.size()) return;
    gx_[i].drive.fuel.fuel = liters, gx_[i].aids.fuel = liters;
}

int Session::penalty_seconds(size_t i) const {
    if (i >= cars_.size() || cars_[i].finished != 0) return 0;
    const int steps = prologue_ ? prologue_feel_[i].penalty : gt4_rules_ ? gx_[i].aids.start_count : 0;
    return (steps + 59) / 60;
}

bool Session::held_to_pace(size_t i) const {
    if (i >= cars_.size() || !gt4_rules_) return false;
    rules::AidRace race = aid_race_;
    race.start_speed = pace_kmh_[i];
    u32 speed = 0;
    return rules::start_pace(cars_[i], race, speed) == 1;
}

int Session::gear_for_speed(size_t i, gt3r::ee::F speed) const {
    if (i >= cars_.size() || !gt4_ready_) return 0;
    return rules::gear_for_speed(cars_[i], gx_[i].drive, speed);
}

void Session::new_tire(size_t i, int wheel) {
    if (i < cars_.size() && wheel >= 0 && wheel < 4) rules::new_tire(cars_[i], gx_[i].wear, wheel, tables_.wear);
}

void Session::change_tires(size_t car, const Spec& spec, const Program& program, u32 axles) {
    if (car >= cars_.size() || !gt4_ready_) return;
    convert_tire_records(spec, program, blocks_[car], axles); // (0x361570)
    reload_tires(car, program);
}

void Session::retune_tires(size_t car, const Program& program, u32 axles) {
    if (car >= cars_.size() || !gt4_ready_) return;
    convert_base_grips(program, blocks_[car], axles); // (0x361798)
    reload_tires(car, program);
}

// The step reads the tire records from the block (P + 0x410 + 0x1EC r, the index P + 0xF98): ours from the record, read again.
void Session::reload_tires(size_t car, const Program& program) {
    Record r;
    r.car = cars_[car];
    r.car.p = {};
    load_params(blocks_[car], program, r);
    gx_[car].tires.tire = r.x.tires.tire, gx_[car].tires.tire_index = r.x.tires.tire_index;
    cars_[car].p.tire = r.car.p.tire, cars_[car].p.tire_index = r.car.p.tire_index;
}

void Session::set_course_kind(const Program& program, u8 kind) {
    course_kind_ = kind;
    loose_ = u8(kind - 2) < 2;
    // (0x34C998: the category the aids and the bump tables go by: dirt 1, snow 2, else 0)
    const u8 category = kind == 2 ? 1 : kind == 3 ? 2 : 0;
    aid_race_.course_kind = category;
    if (gt4_ready_) tables_.bumps = rules::bump_tables(program, category);
}

void Session::set_line_heading(size_t car, F heading, std::optional<u8> mode) {
    if (car >= line_heading_.size()) return;
    line_heading_[car] = heading;
    if (mode) gx_[car].input.driver_32 = *mode;
}

void Session::set_driver_aids(size_t car, const gt3r::sim::exact::Aids& block) {
    if (car < driver_aids_.size()) driver_aids_[car] = block;
}

void Session::set_driver_aids(size_t car, const gt3r::sim::exact::Aids& block, const std::array<F, 3>& grip) {
    set_driver_aids(car, block);
    if (car < driver_grip_.size()) driver_grip_[car] = grip;
}

void Session::hold_once(std::span<const race::CarInput> inputs, const Decider& decide, const std::function<void()>& near_pass) {
    holding_ = true;
    step_once(inputs, decide, near_pass);
    holding_ = false;
}

// Prologue's set-up of a car on its start place (0x3C93A0's): with the nose at the place.
void Session::place(size_t i, const course::Runway::Place& at, bool by_front, s32 hint, const F* line_heading) {
    ex::Car& c = cars_[i];
    // The record's heading: the place's turned half a turn (forward is (sin, cos) of the place's in x, z; 0x40490FDA, 0x388138).
    const F heading = line_heading ? *line_heading : F(at.heading) + F::raw(0x40490FDA);
    F x = F(at.pos.x), y = F(-at.pos.z);
    const F front = c.p.body_front;
    if (by_front) { // (a start on a driving line, 0x3C93A0's kinds 1 .. 5, stands the car itself there)
        x = x + front * gt3r::ee::sin(heading);
        y = y - front * gt3r::ee::cos(heading);
    }
    GroundHit h;
    const bool under = ground_->under({x.host(), at.pos.y, -y.host()}, h);
    const F ground = under ? F(h.point.y) : F(at.pos.y);
    c.pos.x = x, c.pos.y = y;
    c.pitch = k0, c.roll = k0, c.heading = heading;
    c.road_seg = -1;
    c.pos.z = ground + c.p.cog_height;
    // The pose (0x3C89D8): Gran Turismo 4's axes, the wheels' points asked of the road as its ground contact asks them, its
    // ground frame.
    const auto axes = [&] { rules::body_axes(c.pitch, c.roll, c.heading, c.fwd, c.lat, c.up); };
    ex::Ground q; // (the place's ground by the course's single-point query, 0x3881F8 = Gran Turismo 3's 0x18FA80; its segment is the car's)
    q.x = x, q.z = -y, q.h = F(at.pos.y), q.seg = hint;
    course_query_->ground(q);
    if (!q.miss) c.pos.z = q.height + c.p.cog_height;
    c.road_seg = q.seg;
    axes();
    rules::hub_offsets(c, prologue_cars_[i].layout); // (0x3B4600 = 0x345A20)
    for (size_t w = 0; w < 4; ++w) {
        ex::Wheel& wheel = c.w[w];
        ex::Ground& g = c.g[w];
        g.x = c.pos.x + wheel.hub.x, g.z = -(c.pos.y + wheel.hub.y), g.h = c.pos.z + wheel.hub.z;
        g.seg = c.road_seg;
        course_query_->ground(g);
        wheel.ground = wheel.ground0 = g.miss ? q.height + wheel.hub.z : g.height;
        wheel.surface = g.miss ? 0 : u8(surface_index(g.material, g.flags)), wheel.x25 = g.miss ? 0 : g.x32, wheel.surface_flags = g.miss ? 0 : g.flags;
        extra_[i].kinds[w] = g.miss ? 0 : g.flags, extra_[i].materials[w] = g.miss ? 0 : g.material;
    }
    prologue::pose_wheels(c, prologue_cars_[i], *prologue_); // (0x3C89D8's wheels, over the layout)
    prologue::ground_frame(c);
    c.pitch = c.ground_pitch, c.roll = c.ground_roll;
    c.pitch = c.pitch + ex::atan2(c.behaviour, c.p.ride_height[0] - c.p.ride_height[1], c.p.wheelbase);
    axes();
    c.pos.z = c.ground_pos.z + c.up.z * c.p.cog_height;
    rules::hub_offsets(c, prologue_cars_[i].layout);
    c.lag_heading = c.heading, c.lag_pitch = c.pitch;
    rules::view_start(c, gx_[i].feel.view); // (0x3455F0)
    prologue::standing_start(c, prologue_cars_[i]); // (0x3C8E10)
    prologue::tyres_start(c, prologue_cars_[i], race_.prep.wear); // (0x3C8878)
    rules::step_length(c); // (0x3C9F00)
    c.best_lap = 0x157529FF;
    c.rank = gt3r::s8(i + 1);
    c.x16d1 = 1;
    c.dist_total = k0;
    // (0x3B41E8, 0x3C8E10: the view's lags, the torque's share and the steering force's byte at rest)
    c.lag_heading = c.lag_pitch = k0, c.steer_force = 0, c.x16d0 = 1, c.x16d1 = 0;
    c.f3e4 = course_query_->progress(c.pos.x, c.pos.z, -c.pos.y, c.road_seg);
    prologue::part_start(c, prologue_cars_[i], prologue_feel_[i]); // (0x3B1BD0)
    prologue::hybrid_start(c, prologue_cars_[i]);                  // (0x3CC0B8)
    prologue_feel_[i].force = {};                                  // (0x3BC7B0)
    rules::save_previous(c, prologue_cars_[i].layout); // (Prologue's 0x3B2480 = Gran Turismo 4's 0x343ED0 in its layout)
    const rules::SpeedTables& k = speed_tables_[i]; // (Prologue's 0x3B25F0: Gran Turismo 4's 0x344040 on its special row, no lean's view)
    rules::wheel_spin(c, gx_[i].feel.anim, prologue_cars_[i].layout, k.special_x10, c.p.special, F(), k.throttle_share, k.brake_share);
}

// The ground contact (phases 16 .. 18: the query points 0x3697A8, the road under each wheel 0x344458, then 0x369888).
void Session::ground_contact(ex::Car& c, Extra& x) {
    const size_t car = size_t(&c - cars_.data());
    if (prologue_) { // (Prologue's 0x3754D8 on its GTRW road, as the program queries it)
        prologue::ground_contact(c, prologue_cars_[car], *course_ground_, prologue_->bumps, pit_rule_.pits);
        for (size_t i = 0; i < 4; ++i) x.kinds[i] = c.g[i].flags, x.materials[i] = c.g[i].material;
        return;
    }
    rules::query_points(c, gx_[car].body, layouts_[car]);
    for (size_t i = 0; i < 4; ++i) {
        ex::Wheel& w = c.w[i];
        ex::Ground& g = c.g[i];
        GroundHit h;
        const F at[3] = {g.x, g.h + F::raw(0x40A00000), g.z}; // (0x395760: from 5 m above)
        const bool hit = ground_->query(at, h);
        fill(g, hit, h);
        if (!japan_) level_steep(g);
        if (!hit) {
            w.bump = k0;
            continue;
        }
        x.kinds[i] = h.flags;
        x.materials[i] = h.material;
        w.ground0 = g.height, w.ground = g.height;
        w.surface = u8(surface_index(h.material, h.flags)), w.x25 = 0, w.surface_flags = g.flags;
    }
    // Gran Turismo 4's bumps (0x369888) on its 24 surfaces, from the materials and flags the query found.
    {
        std::array<u8, 4> surface{}, material{};
        for (size_t i = 0; i < 4; ++i) material[i] = x.materials[i], surface[i] = u8(surface_index(x.materials[i], x.kinds[i]));
        rules::road_bumps(c, layouts_[car], tables_.bumps, surface, material);
        rules::course_out(c, gx_[car], layouts_[car], tables_.bumps.soft); // (0x369888's end: soft ground, the pit lane, leaving the course)
    }
    c.x535 = u8(c.x535 & 0xEF);
    c.road_seg = c.g[0].seg;
    for (const ex::Ground& g : c.g)
        if (!g.miss && (g.flags & 1)) c.x535 = u8(c.x535 | 0x10);
}

// Phase 12 in the engine's order, the ground contact ours.
void Session::chassis(size_t i) {
    ex::Car& c = cars_[i];
    Extra& x = extra_[i];
    if (gt4_rules_) rules::hub_offsets_xy(c, layouts_[i]); // (0x3458D0: by the wheel layout)
    else rules::hub_offsets_xy(c, prologue_cars_[i].layout); // (Prologue's 0x3B44B0: 0x3458D0 in its layout)
    if (gt4_rules_) rules::speed_ramp(c, layouts_[i]); // (0x345A50)
    else rules::speed_ramp(c, prologue_cars_[i].layout); // (0x3B4630: 0x345A50 in its layout)
    ground_contact(c, x);
    if (gt4_rules_) { // Gran Turismo 4's suspension and attitude (0x36A490 .. 0x36BA88)
        sim::Extra& g = gx_[i];
        const rules::WheelLayout& l = layouts_[i];
        rules::terrain(c, g.body, l);
        rules::suspension(c, g.body, g.chassis, l, tables_.body, {g.steer.axle_load, g.wear.category, g.phases.special[0]});
        // The attitude (0x36B0C8), first its start hold while the hold counter runs (0x36AE20), turning the car to its pit
        // box's heading (0x46BE70: the stop line's point F + 0x4B7), where the car was stood.
        if (!rules::attitude_hold(c, g.body, hold_heading_[i] ? *hold_heading_[i] : c.heading)) rules::attitude(c, g.body, g.chassis, g.tires, l, tables_.body);
        rules::bump_nudge(c, g.body, l);
    } else {
        prologue::terrain(c, prologue_cars_[i]);                // (Prologue's 0x375D00)
        prologue::suspension(c, prologue_cars_[i], *prologue_); // (Prologue's 0x375F58)
        prologue::attitude(c, prologue_cars_[i].layout, *prologue_, prologue_cars_[i].in_line_lean); // (0x3765F8)
        prologue::bump_nudge(c, prologue_cars_[i]);                                                // (0x376EC8)
    }
    if (gt4_rules_) { // (0x36CEE8: into the conductor's pad block; the record's byte kept with it)
        rules::pad_rumble(c, layouts_[i], gx_[i].feel.pad);
        c.rumble = gx_[i].feel.pad[1];
    } else // (0x3CE1A8: into the conductor's pad block; the engine's record byte not Prologue's)
        prologue::pad_rumble(c, prologue_cars_[i].layout, gx_[i].feel.pad);
    if (gt4_rules_) { // (0x353EE8: into the pad block; the engine's byte kept with it)
        rules::ForceRace fr;
        if (i < wheel_options_.size()) fr.strength = wheel_options_[i][0], fr.turn_factor = wheel_options_[i][1];
        fr.loose = aid_race_.course_kind != 0; // (0x34C998)
        rules::steer_force(c, gx_[i], layouts_[i], tables_.force, tables_.steer, fr);
        c.steer_force = gx_[i].force.out;
    } else { // (0x3BC7F0: into the pad block; the engine's byte kept with it)
        prologue::steer_force(c, prologue_feel_[i].force, prologue_cars_[i], prologue_force_, prologue_->steer, race_.aids.course_category);
        c.steer_force = prologue_feel_[i].force.out;
    }
    if (gt4_rules_) rules::slide_effects(c, layouts_[i], tables_.slide, course_kind_); // (0x367148)
    else prologue::tire_effects(c, prologue_cars_[i].layout, prologue_slide_, race_.aids.course_category); // (0x3CB1E0)
    if (gt4_rules_) rules::engine_sound(c, tables_.feel, gx_[i].drive.d.kind, rules::draw_mode(c, 0, 0, 0)); // (0x350080)
    else prologue::engine_sound(c, prologue_feel_tables_); // (0x3B9020)
    if (gt4_rules_) rules::effects_reset(c, layouts_[i], rules::draw_mode(c, 0, 0, 0)); // (0x366718; no ghosts here)
    else rules::effects_reset(c, prologue_cars_[i].layout, prologue::draw_mode(c, 0, 0)); // (0x3CA7B0 = 0x366718, Prologue's draw mode)
    if (gt4_rules_) rules::view_follow(c, gx_[i].feel.view, tables_.feel); // (0x345658)
    else prologue::view_follow(c, gx_[i].feel.view, prologue_feel_tables_); // (0x3B4238)
    if (gt4_rules_) rules::hub_offsets(c, layouts_[i]); // (0x345A20)
    else rules::hub_offsets(c, prologue_cars_[i].layout); // (0x3B4600 = 0x345A20)
    if (gt4_rules_) { // (0x36C9F8: the pitch before the roll; 0x35D350)
        rules::body_axes(c);
        rules::ground_frame(c, layouts_[i]);
    } else { // (Prologue's 0x377310 and 0x3C4D80)
        rules::body_axes(c);
        prologue::ground_frame(c);
    }
    if (gt4_rules_) rules::speeds(c, gx_[i].speeds, layouts_[i], speed_tables_[i], gx_[i].body.in_line_x480); // (0x35DE20)
    else prologue::speeds(c, prologue_feel_[i], prologue_cars_[i].layout, speed_tables_[i], race_.prep.condition); // (0x3C5740)
    if (gt4_rules_) {
        const rules::SpeedTables& k = speed_tables_[i];
        rules::wheel_spin(c, gx_[i].feel.anim, layouts_[i], k.special_x10, gx_[i].wear.category, gx_[i].body.in_line_x65c, k.throttle_share, k.brake_share); // (0x344040)
        std::array<rules::TireEmit, 4> e;
        const int n = rules::tire_emits(c, layouts_[i], gx_[i].wear.category, e); // (0x3668F0)
        emits_.insert(emits_.end(), e.begin(), e.begin() + n);
        rules::sway(c, gx_[i].feel.view, tables_.feel, gx_[i].feel.blend); // (0x34A668, 0x34A788)
    } else { // (0x3B25F0 = 0x344040)
        const rules::SpeedTables& k = speed_tables_[i];
        rules::wheel_spin(c, gx_[i].feel.anim, prologue_cars_[i].layout, k.special_x10, c.p.special, F(), k.throttle_share, k.brake_share);
    }
}

// The strongest of the step's hits by kind, for the license tests' judge (a car's only at the front and its corners: the part's
// class under 3, 0x35FE80 with 0x35FBC8; Prologue's 0x3C61D8 with 0x3C5F40).
void Session::judge_hits() {
    for (Extra& x : extra_) x.wall_hit = x.car_hit = 0;
    for (const collide::Hit& h : hits_) {
        Extra& x = extra_[size_t(h.car)];
        if (h.kind == 1 && rules::part_class(h.part) >= 3) continue;
        float& most = h.kind == 0 ? x.wall_hit : x.car_hit;
        most = std::max(most, h.strength.host());
    }
}

// The collision step (phase 13: 0x3F4B20, 0x45BB60, 0x3F4C18): every car's body moved through the step against the
// road's walls and the other cars.
void Session::collide() {
    if (prologue_collide_) { // Prologue's (0x3B6FB8 with 0x41CA90)
        hits_.clear();
        prologue_collide_->step(cars_, prologue_contacts_, &hits_);
        for (size_t i = 0; i < cars_.size() && i < prologue_contacts_.size(); ++i) {
            const prologue::Collision::Contact& k = prologue_contacts_[i];
            extra_[i].contact = k.strength, extra_[i].contact_kind = k.kind, extra_[i].contact_car = k.car;
        }
        judge_hits();
        for (const collide::Hit& h : hits_) { // (each as it was met: 0x3B9430 -> the conductor's virtual 45)
            u16& left = prologue_feel_[size_t(h.car)].penalty;
            if (prologue::hit_penalty(cars_[size_t(h.car)], hit_rules_, h.kind, h.part, h.strength, left != 0)) left = u16(hit_rules_.penalty * 60);
        }
        return;
    }
    for (size_t i = 0; i < cars_.size(); ++i) { // 0x3F4B20
        collide::Body& b = bodies_[i];
        const ex::Car& c = cars_[i];
        b.cx = c.pos.x, b.cy = c.pos.y, b.cz = c.pos.z;
        b.cvx = c.vel.x, b.cvy = c.vel.y, b.cvz = c.vel.z;
        b.pitch = c.pitch, b.roll = c.roll, b.heading = c.heading;
        b.yaw_rate = c.yaw_rate;
        b.hint = c.road_seg;
        collide::CarIn& in = body_cars_[i];
        in.dt = c.dt;
        in.ghost = c.ghost != 0;
        in.player = c.control == 0 && c.driver_kind == 0;
        // F +0x45C, the steering's value as the input phase (0x349FD0) leaves it; Prologue's 0x348800 of the command
        if (gt4_rules_) in.steer = gx_[i].input.steer_view;
        else {
            const F v = c.steer_cmd * F::raw(0x40747648), one = F::raw(0x3F800000), minus = F::raw(0xBF800000);
            in.steer = one < v ? one : v < minus ? minus : v;
        }
        in.rumble = &cars_[i].hit_rumble;
        if (!posed(i)) continue;
        // A posed car: its body starts back along the posed motion (the pose is the end of this step), from its own outline, with
        // none of the last step's contacts held.
        b.cx = c.pos.x - (c.vel.x * c.dt), b.cy = c.pos.y - (c.vel.y * c.dt), b.cz = c.pos.z - (c.vel.z * c.dt);
        b.heading = c.heading - (c.yaw_rate * c.dt);
        b.have_points = 0;
        for (collide::Point& q : b.p) q.flags = 0;
        in.player = false;
    }
    hits_.clear();
    car_contacts_.clear();
    collide::step_all(bodies_, body_cars_, *walls_, gt4_rules_ ? &hits_ : nullptr);
    for (const collide::Hit& h : hits_) // (each pair's hit once: the car whose side was met)
        if (h.kind == 1 && h.part >= 8 && h.other >= 0) car_contacts_.push_back({h.car, h.other, h.x.host(), -h.y.host(), h.jx.host(), -h.jy.host()});
    // The hit records (0x350530, in the step's order): the moods, the incident count, the conductor's judge, the pad's record.
    judge_hits();
    for (const collide::Hit& h : hits_)
        if (!posed(size_t(h.car))) rules::hit(cars_[size_t(h.car)], gx_[size_t(h.car)], mood_tables_, hit_rules_, rules::Judge::Penalty, &pylons_hit_, h.kind, h.part, h.strength);
    for (size_t i = 0; i < cars_.size(); ++i) { // 0x3F4C18
        collide::Body& b = bodies_[i];
        ex::Car& c = cars_[i];
        // The hit's record for the in-car view (cond + 0xCAB8 + 0x30 i + 0x1C ..), from the record's velocity before this.
        if (gt4_rules_) rules::view_jolt(c, {b.cvx, b.cvy, b.cvz}, gx_[i].feel.view, rules::jolt_limits(tables_.feel, course_kind_));
        if (!posed(i)) { // (a posed car's record keeps the pose: its owner's machine answers its hits)
            c.pos = {b.cx, b.cy, b.cz};
            c.vel = {b.cvx, b.cvy, b.cvz};
            c.heading = b.heading, c.yaw_rate = b.yaw_rate;
        }
        // The step's contact as the collision step leaves it on the body: the summed impulses' strength (at most 1),
        // whether a wall or a car was met, and the car: one that was met this step whose edge this body's vertex met
        // (the body's last pair), or whose vertex met this body's edge (that body's last pair), or on whose edge a
        // vertex of this body is held.
        Extra& x = extra_[i];
        x.contact = b.car_hit || b.wall_hit ? std::min(b.strength.host(), 1.0f) : 0.0f;
        x.contact_kind = b.car_hit ? 2 : b.wall_hit ? 1 : 0;
        x.contact_car = -1;
        if (b.car_hit) {
            auto met = [&](int k) { return k >= 0 && size_t(k) < bodies_.size() && size_t(k) != i && bodies_[size_t(k)].car_hit; };
            if (met(b.other) && size_t(bodies_[size_t(b.other)].other) != i) x.contact_car = b.other;
            for (size_t k = 0; x.contact_car < 0 && k < bodies_.size(); ++k)
                if (met(int(k)) && size_t(bodies_[k].other) == i) x.contact_car = int(k);
            for (const collide::Point& q : b.p)
                if (x.contact_car < 0 && (q.flags & 2) && met(q.other)) x.contact_car = q.other;
            if (x.contact_car < 0 && met(b.other)) x.contact_car = b.other;
        }
    }
}

void Session::step_once(std::span<const race::CarInput> inputs, const Decider& decide, const std::function<void()>& near_pass) {
    const u8 course_kind = race_.aids.course_category == 0xFF ? 0 : race_.aids.course_category; // (the course's category, 0xFF none)
    // The race's countdown (the race information's +0xBC; 0x34C210): the cars held while it runs.
    const bool countdown = holding_ || countdown_ > 0;
    race_.prep.start_count = countdown ? 1 : 0; // (Prologue's prep reads the race's hold)
    emits_.clear();
    // The step's phases run one after another over every car, as the program's (0x34DB30): a driver decides (phase 5) while no
    // car has moved yet. Here the phases before the decision, the decision and the input, and the rest.
    std::vector<race::CarInput> car_inputs(cars_.size());
    std::vector<const std::array<F, 3>*> grips(cars_.size());
    for (size_t i = 0; i < cars_.size(); ++i) {
        if (posed(i)) continue; // (an online race's other car: it stands where its last pose left it until phase 13)
        ex::Car& c = cars_[i];
        race::CarInput& in = car_inputs[i];
        if (i < inputs.size()) in = inputs[i];
        // (a computer's car: its driver's grip, 0x467470; so a player's car its driver drives, driver kind not 0)
        const std::array<F, 3>* grip = grips[i] = (in.computer || c.driver_kind != 0) && driver_grip_[i] ? &*driver_grip_[i] : nullptr;
        if (gt4_rules_) {
            sim::Extra& g = gx_[i];
            const rules::WheelLayout& l = layouts_[i];
            rules::save_previous(c, l);                                  // phase 1 (0x343ED0)
            rules::layout7_step(c, g);                                   // phase 2 (0x355E10)
            rules::moods(c, g, mood_tables_, l, tables_.bumps.soft, 0);  // phase 3 (0x35CA60; ❓ no pass-by states: no rival)
            rules::start_hold(c, countdown, start_counters_[i]);          // (0x34C210 and the car's own counter)
            { // phase 4 (0x357700; the pit stop's counter 0x35C0B8 not when the caller keeps it: set_pit_hold)
                const bool caller_pit = i < pit_by_caller_.size() && pit_by_caller_[i];
                const u16 hold = c.hold;
                if (caller_pit) c.hold = 0;
                rules::prep(c, g, l, tables_, grip);
                if (caller_pit) c.hold = hold;
            }
        } else { // phases 1 and 4 (0x3B2480: Gran Turismo 4's 0x343ED0; 0x3BF608: Prologue's)
            rules::save_previous(c, prologue_cars_[i].layout);
            prologue::prep(c, prologue_cars_[i], prologue_feel_[i], prologue_step_, race_.prep.start_count, race_.prep.wear);
        }
    }
    for (size_t i = 0; i < cars_.size(); ++i) {
        if (posed(i)) { // (its driver plans along all the same: its line's heading and mode, for its prediction's active steering)
            race::CarInput none;
            if (decide) decide(i, none);
            continue;
        }
        ex::Car& c = cars_[i];
        Extra& x = extra_[i];
        race::CarInput& in = car_inputs[i];
        // The driver's frame: a recorded one, or an analog pad's from the input's fields.
        rules::PadFrame f;
        if (in.pad) f = rules::PadFrame::from_bytes(in.pad->bytes.data());
        else {
            f.flags = 1 | 2 | 4, f.kind = 3;
            f.steer = gt3r::s16(std::lround(std::clamp(-in.steer, -1.0f, 1.0f) * 4096.0f));
            const u16 throttle = u16(std::lround(std::clamp(in.throttle, 0.0f, 1.0f) * 4096.0f));
            if (in.reverse) f.flags |= 8, f.back = throttle;
            else f.throttle = throttle;
            f.brake = u16(std::lround(std::clamp(in.brake, 0.0f, 1.0f) * 4096.0f));
            f.third = in.handbrake ? 1 : 0;
            const u8 buttons = u8((in.shift_up ? 1 : 0) | (in.shift_down ? 2 : 0));
            const u8 pressed = u8(buttons & ~x.prev_buttons);
            x.prev_buttons = buttons;
            f.shift = gt3r::s8(pressed & 1 ? 1 : pressed & 2 ? -1 : 0);
        }
        // A computer driver's outputs into the controls as the program's drivers write them (0x464F38).
        auto computer_outputs = [&] {
            if (!prologue_) c.full_throttle = 1; // (Prologue's: pad_watched)
            c.throttle_pedal = c.throttle = gt3r::ee::F(std::clamp(in.throttle, 0.0f, 1.0f));
            if (gt4_rules_) rules::brake_pedal(c, layouts_[i], F(std::clamp(in.brake, 0.0f, 1.0f))); // (0x343D60)
            else rules::brake_pedal(c, prologue_cars_[i].layout, F(std::clamp(in.brake, 0.0f, 1.0f))); // (0x3B2338 = 0x343D60)
            c.reverse_req = gt3r::s8(in.reverse ? 1 : 0);
            if (in.shift_lock) c.shift_lockout = in.shift_lock;
            c.shift_req = 0;
        };
        // The clutch's request (0x3F3400, for an ordinary gearbox): released for a stopped driver (kind 8); racing, with the
        // clutch open it is requested once the rpm passes three quarters of the up-shift speed, with it closed it stays
        // requested down to idle. (Under the start's hold and the hold counter the program leaves it as it was: ours 0.)
        auto computer_clutch = [&] {
            const F one = gt3r::ee::F::raw(0x3F800000);
            if (prologue_) { // (0x3E8C98)
                c.handbrake = c.driver_kind == 8 ? one : F(); // (0x3DED98)
                if (c.p.d.kind == 3) rules::hybrid_clutch_request(c);
                else if (c.race_hold != 0 || c.hold != 0 || c.driver_kind == 8) c.clutch_req = F();
                else if (c.clutch == 0) c.clutch_req = 3 * s32(c.p.d.up_rpm) / 4 < s32(c.rpm) ? one : F();
                else c.clutch_req = s32(c.rpm) < s32(c.p.e.idle) ? F() : one;
                return;
            }
            if (c.race_hold != 0 || c.hold != 0 || c.driver_kind == 8) c.clutch_req = F();
            else if (!gt4_rules_) c.clutch_req = one;
            else if (c.clutch == 0) c.clutch_req = s32(c.rpm) > ((s32(gx_[i].drive.d.up_rpm) * 3) >> 2) ? one : F();
            else c.clutch_req = s32(c.rpm) < s32(c.p.e.idle) ? F() : one;
            // (a hybrid one-speed box's: 0x348368)
            if (gt4_rules_ && gx_[i].drive.d.kind == 3) rules::hybrid_clutch_request(c);
        };

        if (gt4_rules_) {
            sim::Extra& g = gx_[i];
            const rules::WheelLayout& l = layouts_[i];
            if (decide) decide(i, in);
            // (the masses with the fuel, 0x354AC0, as the fuel's state has them, and the fuel the aids read)
            rules::masses(c, g.drive.fuel, g.chassis.mass, g.body.sprung_mass);
            g.aids.fuel = g.drive.fuel.fuel, g.aids.fuel_capacity = g.drive.fuel.capacity;
            // Phase 5 (0x349FD0): the driver's input, by the control source (a computer's car 2, the B-spec car 1).
            c.control = in.computer ? gt3r::s8(in.control) : 0;
            rules::post_mail(f, mail_[i], c.control, !in.computer);
            rules::InputRace race;
            race.course_kind = course_kind_;
            rules::InputHooks hk;
            hk.computer_clutch = computer_clutch;
            hk.computer_outputs = [&] {
                computer_outputs();
                if (c.driver_kind == 8) c.handbrake = F::raw(0x3F800000);
            };
            hk.ground = [&](const F p[3]) {
                rules::GroundAnswer a;
                GroundHit h;
                const F at[3] = {p[0], p[1] + F::raw(0x40A00000), p[2]};
                if (ground_->query(at, h)) a.found = true, a.height = F(h.point.y), a.triangle = u32(u16(gt3r::s16(h.cluster))) << 16 | u32(u16(h.triangle));
                return a;
            };
            race.line_heading = line_heading_[i] ? *line_heading_[i] : F();
            tables_.pad.active_on = line_heading_[i] ? active_on_ : 0;
            rules::driver_input(c, g, l, tables_.pad, tables_.steer, race, hk, f);
            rules::stop_count(c, g); // phase 6 (0x35D1D0)
        } else {
            if (decide) decide(i, in);
            c.control = in.computer ? gt3r::s8(in.control) : 0;
            ex::PadFrame e;
            e.flags = f.flags, e.kind = f.kind == 6 && !prologue_ ? 4 : f.kind, e.shift = f.shift, e.steer = f.steer, e.throttle = f.throttle;
            e.brake = f.brake, e.back = f.back, e.third = f.third;
            if (in.computer || (prologue_ && c.driver_kind == 1)) { // (a player's car its driver brings to the line: 0x3DED50)
                if (prologue_) prologue::pad_watched(c, e, *prologue_, prologue_cars_[i].special_row);
                computer_outputs();
                computer_clutch();
            } else {
                if (prologue_) prologue::driver_input_pad(c, race_.pad, e, course_kind, prologue_cars_[i].layout, *prologue_, prologue_cars_[i].special_row);
            }
        }
    }
    for (size_t i = 0; i < cars_.size(); ++i) {
        if (posed(i)) continue;
        ex::Car& c = cars_[i];
        const race::CarInput& in = car_inputs[i];
        const std::array<F, 3>* grip = grips[i];
        // A computer driver's own command: the road wheels' angle as the game's drivers set it (0x464F38 writes it into the
        // steering command directly), within the full lock, past the pad's lock curve (no later phase reads the bounds).
        if (!std::isnan(in.steer_angle)) {
            const gt3r::ee::F lock = c.p.max_lock;
            c.steer_cmd = prologue_ ? F(in.steer_angle) : F(std::clamp(in.steer_angle, -lock.host(), lock.host())); // (Prologue's: as it is)
            if (prologue_) prologue::ai_steer_pct(c); // (0x3DDC40)
            // (F +0x45C as the computer's path of 0x349FD0 makes it of the command 0x464F38 wrote)
            if (gt4_rules_) gx_[i].input.steer_view = rules::steer_unit(c.steer_cmd) * F::raw(0x3F2AACD9);
        }
        if (gt4_rules_) {
            // Gran Turismo 4's steering (0x3F7EA8): the angles, the follower, the slip angle's offset and the compliance.
            sim::Extra& g = gx_[i];
            rules::wheel_steer(c, g.steer, g.tires, layouts_[i], tables_.steer);
        } else prologue::wheel_steer(c, prologue_cars_[i], *prologue_);
        if (gt4_rules_) rules::slip_phase(c, gx_[i], layouts_[i], tables_);
        else prologue::slip_ratios(c, prologue_cars_[i].tires, prologue_cars_[i].layout, *prologue_);
        if (gt4_rules_) {
            // Gran Turismo 4's aids (0x3F79A0): a computer's car (control source 2) by its driver's block, and so a
            // player's car its driver drives (driver kind not 0, not in a pit stop's hold F +0x4BA), 0x3F7828.
            const ex::Aids* driver = (in.computer || (c.driver_kind != 0 && c.hold == 0)) && driver_aids_[i] ? &*driver_aids_[i] : nullptr;
            sim::Extra& g = gx_[i];
            aid_race_.start_speed = pace_kmh_[i];
            rules::aids(c, g.aids, g.tires, g.drive, layouts_[i], tables_.aids, aid_race_, driver);
        } else { // Prologue's (0x3E0838)
            if ((in.computer || c.driver_kind != 0) && driver_aids_[i]) c.ai.aids = *driver_aids_[i];
            prologue::AidRace r;
            r.dirt = loose_, r.speed_cap = aid_race_.speed_cap, r.penalty_cap = aid_race_.start_cap;
            r.penalty = c.driver_kind != 5 && prologue_feel_[i].penalty != 0;
            if (r.penalty) --prologue_feel_[i].penalty; // (0x3C5FE8)
            prologue::aids(c, prologue_cars_[i], prologue_aids_, r, race_.aids);
        }
        if (gt4_rules_) rules::dynamics(c, gx_[i], layouts_[i], tables_, grip);
        else prologue::dynamics(c, prologue_cars_[i], race_.statics, race_.gears, race_.class_grip, *prologue_);
        if (gt4_rules_) rules::brake_heat(c, layouts_[i], tables_.brake_heat, gx_[i].drive.d.tire_radius);
        else prologue::brake_heat(c, prologue_cars_[i].layout, prologue_->brake_heat); // (0x3B3810)
        if (prologue_) prologue::clear_hit(c); // phase 12 (0x3B9280)
        if (gt4_rules_) rules::clear_hit(gx_[i].phases); // phase 12 (0x350308)
    }
    // (0x34DB30 after phase 12, before the collision step: each car's recent hit's steps counted down)
    if (gt4_rules_)
        for (size_t i = 0; i < cars_.size(); ++i)
            if (!posed(i)) rules::hit_steps(gx_[i].phases);
    // Between phases 12 and 13, where the program takes the other machines' cars in (0x3F1368): the posed cars at the step's end.
    for (size_t i = 0; i < posed_.size(); ++i)
        if (posed(i)) take_pose(i);
    collide();
    if (near_pass) near_pass();
    if (gt4_rules_) {
        // Phase 14 (0x3F4638): which cars are near which, the slipstream's targets; phase 15 (0x3F28B8): the part that
        // changes with speed.
        std::vector<rules::NearCar> near(cars_.size());
        for (size_t i = 0; i < cars_.size(); ++i) near[i] = {&cars_[i], &gx_[i].near};
        rules::proximity(near, pairs_, F(road_->length), 0, japan_, simplified_chinese_);
        for (size_t i = 0; i < cars_.size(); ++i)
            if (!posed(i)) rules::speed_part(cars_[i], gx_[i].near, gx_[i].body.speed_part_kind, gx_[i].chassis.speed_part_state);
    } else if (prologue_)
    {
        prologue::proximity(cars_, prologue_near_); // phase 14 (0x3DC1C8)
        for (size_t i = 0; i < cars_.size(); ++i) prologue::part_step(cars_[i], prologue_cars_[i], prologue_feel_[i]); // phase 15 (0x3B1C58)
    }
    for (size_t i = 0; i < cars_.size(); ++i) {
        ex::Car& c = cars_[i];
        if (posed(i)) {
            publish(i);
            continue;
        }
        chassis(i);
        if (gt4_rules_) {
            // Phases 20 .. 22: the tire wear (0x352EA0, by the race's wear rules), the pit flags (0x353218's: the computer
            // drivers' pit flow, sim/ai), the flaps (0x35A678).
            rules::tire_wear(c, gx_[i].wear, gx_[i].tires, layouts_[i], tables_.wear); // (0x352EA0)
            rules::flaps(c, layouts_[i], random_state_);
        } else { // phases 20 .. 22 (0x3BBBB8, 0x3BBD80 with the race's conductor's pit rule, 0x3C26F0)
            prologue::tire_wear(c, prologue_cars_[i], race_.prep.wear);
            prologue::wear_flags(c, prologue_cars_[i], race_.prep.wear, pit_rule_);
            prologue::flaps(c, prologue_cars_[i], prologue_step_, rng_);
        }
        publish(i);
    }
    // (❓ the race flow counts its countdown down after the step)
    if (countdown_ > 0) --countdown_;
    if (!countdown) ++steps_;
}

void Session::step(std::span<const race::CarInput> inputs, float dt) {
    pending_ += dt;
    int guard = 0;
    while (pending_ >= kStep * 0.999f && guard++ < 240) {
        step_once(inputs);
        pending_ -= kStep;
    }
    if (pending_ < 0) pending_ = 0;
}

void Session::publish(size_t i) {
    const ex::Car& c = cars_[i];
    Extra& x = extra_[i];
    race::CarState& s = states_[i];
    s.forward = to_course(c.fwd), s.up = to_course(c.up);
    // The car's right side: forward x up (the course's frame is right-handed: x, y up, z).
    s.right = {s.forward.y * s.up.z - s.forward.z * s.up.y, s.forward.z * s.up.x - s.forward.x * s.up.z, s.forward.x * s.up.y - s.forward.y * s.up.x};
    // The body's reference point: the middle of the wheelbase at the body's underside (the car
    // model's origin). The record keeps the center of mass: the middle is P +0x54 behind it, and it is at its
    // own height above the road; the underside is the ride height above it.
    const Vec3 cog = to_course(c.pos);
    const float back = c.p.x54.host(), lift = (c.p.ride_height[0].host() + c.p.ride_height[1].host()) * 0.5f - c.p.cog_height.host();
    s.position = {cog.x - s.forward.x * back + s.up.x * lift, cog.y - s.forward.y * back + s.up.y * lift, cog.z - s.forward.z * back + s.up.z * lift};
    // (A film's CPRM virtual 8: the lower of the program's two drawn points (car + 0x894 against + 0x888, ex::Car draw_ground /
    // draw_pos, kept as x, z, -y), this far below.)
    {
        const F dx = c.draw_pos.x - c.draw_ground.x, dy = -(c.draw_pos.z - c.draw_ground.z), dz = c.draw_pos.y - c.draw_ground.y;
        s.ground_drop = (dx * c.up.x + dy * c.up.y + dz * c.up.z).host();
    }
    s.velocity = to_course(c.vel);
    s.speed = c.speed.host();
    s.engine_rpm = c.omega.host() * 9.549297f;
    s.gear = c.gear == 0 ? -1 : int(c.gear);
    s.clutch_closed = c.clutch == 1;
    s.throttle = c.throttle.host(), s.brake = c.brake_pedal.host();
    const float lock = c.p.max_lock.host();
    s.steer = lock > 0 ? -c.steer_cmd.host() / lock : 0;
    s.brake_lamps = c.brake_pedal.host() > 0;
    s.reverse_lamps = c.gear == 0;
    s.contact = x.contact, s.contact_kind = x.contact_kind, s.contact_car = x.contact_car;
    s.wall_hit = x.wall_hit, s.car_hit = x.car_hit;
    {
        const rules::ViewState& v = gx_[i].feel.view;
        s.jolt = v.jolt != 0, s.jolt_forward = v.jolt_forward.host(), s.jolt_side = v.jolt_side.host();
        s.nod_given = gt4_rules_ && tables_.feel.sway_pitch_on, s.nod = s.nod_given ? v.sway_pitch.host() : 0.0f;
    }
    s.accel_side = c.a_y.host(), s.accel_up = c.heave_acc.host();
    s.rolling = (gt4_rules_ || prologue_) && c.driver_kind == 1;
    // A wheel back on the ground: loaded at this step's end after a step without load.
    s.landed = false;
    for (size_t w = 0; w < 4; ++w) {
        const bool air = (c.w[w].flags & 1) != 0 || c.g[w].miss;
        if (x.airborne[w] && !air) s.landed = true;
        x.airborne[w] = air;
    }
    // (Gran Turismo 4's rules: the body and the wheels where the game draws them.)
    const bool placed = gt4_rules_ && !prologue_ && i < layouts_.size();
    s.body_placed = placed;
    for (size_t w = 0; w < 4; ++w) {
        const ex::Wheel& wheel = c.w[w];
        race::WheelState& o = s.wheels[w];
        const size_t a = w >> 1;
        const float radius = c.p.tire_radius[a].host();
        o.on_ground = !(wheel.flags & 1) && !c.g[w].miss;
        o.ground = wheel.ground.host(), o.ground_given = true;
        // The wheel's center: over the suspension's point at the wheel, a tire radius above the road
        // while the tire is on it; off the ground it hangs where it was at rest under the body.
        const float px = c.pos.x.host() + wheel.hub.x.host(), py = c.pos.z.host() + wheel.hub.z.host(), pz = -(c.pos.y.host() + wheel.hub.y.host());
        if (placed && w < layouts_[i].count) {
            // As the game draws a wheel (RaceCarParamSponsor's virtual 10: 0x344AA8, 0x344B40, 0x344C08), in the body's frame
            // at 0x344040's point (the center of gravity less P +0x50 along the forward axis): across, the wheel's half track at
            // its travel (+0x08); up, its axle's suspension offset (P block +0x0C) less its suspension travel (+0x94), the road's
            // bump in it, loaded or not; along, half the wheelbase (P +0x18) ahead for a wheel ahead of the center of gravity
            // (the layout's byte +0x3C + w above 0), behind for one behind, none at it.
            const rules::WheelLayout& l = layouts_[i];
            const gt3r::s8 fore = gt3r::s8(l.fore_aft[w]);
            const float across = wheel.half_track.host(), up = c.p.susp[l.axle[w] & 1].offset.host() - wheel.susp.host();
            const float along = fore > 0 ? c.p.wheelbase.host() * 0.5f : fore < 0 ? -c.p.wheelbase.host() * 0.5f : 0.0f;
            const Vec3 at{cog.x - s.forward.x * back, cog.y - s.forward.y * back, cog.z - s.forward.z * back};
            o.center = {at.x + s.right.x * across + s.forward.x * along + s.up.x * up, at.y + s.right.y * across + s.forward.y * along + s.up.y * up,
                        at.z + s.right.z * across + s.forward.z * along + s.up.z * up};
        } else if (o.on_ground) {
            o.center = {px, wheel.ground.host() + radius, pz};
            if (!x.rest_set[w]) x.rest_drop[w] = py - o.center.y, x.rest_set[w] = true;
        } else {
            o.center = {px, py - x.rest_drop[w], pz};
        }
        o.steer = -wheel.steer.host();
        o.spin_rate = radius > 0 ? wheel.rim_speed.host() / radius : 0;
        x.spin[w] = std::fmod(x.spin[w] + o.spin_rate * kStep, 6.2831855f);
        o.spin = x.spin[w];
        o.travel = c.p.susp[a].x_static.host() - wheel.susp.host();
        o.slip = std::clamp(wheel.slip_intensity.host(), 0.0f, 1.0f);
        o.slip_angle = c.t[size_t(w)].slip_angle.host(), o.slip_ratio = wheel.slip_ratio.host();
        o.brake_heat = wheel.brake_heat.host();
        o.surface = x.kinds[w];
        o.material = x.materials[w];
        o.smoke = std::clamp(wheel.smoke_emit.host(), 0.0f, 1.0f);
    }
    // The flaps by the body's wheel slot (0x3D6C18 by the layout's kind: 1 the two-wheeler's 0, 0, 1, 1; 2 0, 0, 1, 2; 3 0, 1,
    // 2, 2; else each slot its own wheel). (The game's 0x3450A8 blends the last step's and this one's by car +0x554 for a
    // draw between steps; a step is drawn here as it ends.)
    {
        static constexpr u8 kSlots[4][4] = {{0, 1, 2, 3}, {0, 0, 1, 1}, {0, 0, 1, 2}, {0, 1, 2, 2}};
        const u8 kind = i < layouts_.size() && layouts_[i].kind < 4 ? layouts_[i].kind : 0;
        for (size_t k = 0; k < 4; ++k) s.flaps[k] = c.w[kSlots[kind][k]].flap.host();
        // The part that changes with speed by the same slots (RaceCarModel::vf3 0x390C90 takes RaceCarParamSponsor's virtual
        // 26, 0x3F2E10, slot by slot until a slot's part is past the kind's: that slot and the later ones keep 0).
        if (placed && i < gx_.size()) {
            const sim::Extra& g = gx_[i];
            for (size_t k = 0; k < 4; ++k) {
                const F part = rules::speed_part_value(g.body.speed_part_kind, g.chassis.speed_part_state, g.near.speed_part_state2, kSlots[kind][k]);
                if (part < F()) break;
                s.speed_parts[k] = part.host();
            }
        }
    }
    float v = 0;
    bool along = false;
    if (gt4_rules_ && !prologue_) {
        // F +0x4A4 at the step's end: the program's distance along the course (0x3955E8 at the center of gravity, the car's
        // road cell F +0x4A8 its hint; 0 where no gate holds the point). The drivers and the laps read it where it is found.
        const F at[3] = {c.pos.x, c.pos.z, -c.pos.y};
        const F d = ground_->course_distance(at, c.road_seg, &along);
        cars_[i].f3e4 = d;
        v = d.host();
    } else if (prologue_ && course_query_) {
        // Prologue's (F + 0x3E8, the conductor's virtual 30: 0x388198 = Gran Turismo 3's 0x18FA20 at the center of gravity; a little
        // below 0 just before the line on some roads, 0 where no checkpoint pair holds the point).
        const F d = course_query_->progress(c.pos.x, c.pos.z, -c.pos.y, c.road_seg);
        cars_[i].f3e4 = d;
        v = d.host(), along = d.bits != 0;
    } else
        along = ground_->distance_along(cog, v, &x.checkpoint);
    if (along) {
        // (The checkpoint pair across the lap's end answers past the length: the line is at 0.)
        if (road_->length > 0 && v >= road_->length && !course_query_) v -= road_->length;
        if (x.has_v && road_->length > 0) {
            const float d = v - x.last_v;
            if (d < -road_->length * 0.5f) ++s.lap;
            else if (d > road_->length * 0.5f) --s.lap;
        }
        // The distance's change a step x 60, F +0x650 (0x358608 after the step, across the line by a lap: phase 14 reads it).
        if (i < gx_.size()) {
            F rate = F();
            if (x.has_v && road_->length > 0) {
                const F s(v), was(x.last_v), lap(road_->length), k60 = F::raw(0x42700000);
                if (was <= s) rate = (was + lap * kHalf < s ? s - (was + lap) : s - was) * k60;
                else rate = (s + lap * kHalf < was ? (s + lap) - was : s - was) * k60;
            }
            if ((!gt4_rules_ || prologue_) && !course_query_) cars_[i].f3e4 = F(v);
            gx_[i].near.course_rate = rate;
        }
        // A start place behind the line: the first lap begins when the car crosses it.
        if (!x.has_v && road_->length > 0 && v > road_->length * 0.5f) s.lap = -1;
        x.last_v = v, x.has_v = true;
        s.course_v = v;
    }
    if (i < shown_.size() && posed(i) && (shown_[i].yaw != 0 || shown_[i].shift.x != 0 || shown_[i].shift.y != 0 || shown_[i].shift.z != 0)) {
        const Shown& d = shown_[i];
        const float cs = std::cos(d.yaw), sn = std::sin(d.yaw);
        auto turn = [&](const Vec3& q) { return Vec3{q.x * cs + q.z * sn, q.y, q.z * cs - q.x * sn}; };
        auto move = [&](const Vec3& q) {
            const Vec3 t = turn({q.x - cog.x, q.y - cog.y, q.z - cog.z});
            return Vec3{cog.x + t.x + d.shift.x, cog.y + t.y + d.shift.y, cog.z + t.z + d.shift.z};
        };
        s.position = move(s.position);
        s.right = turn(s.right), s.up = turn(s.up), s.forward = turn(s.forward);
        // (The turn is about the up axis: the ground under a wheel moves by the shift's height alone.)
        for (race::WheelState& w : s.wheels) w.center = move(w.center), w.ground += d.shift.y;
    }
}

// ---- online races ---------------------------------------------------------------------------------------------------

void Session::set_posed(size_t car, bool on) {
    if (car >= cars_.size()) return;
    posed_.resize(cars_.size(), 0), shown_.resize(cars_.size());
    posed_[car] = on ? 1 : 0;
}

void Session::pose(size_t car, const Session& from, size_t other) {
    if (car >= cars_.size() || other >= from.cars_.size()) return;
    poses_.resize(cars_.size());
    Pose& p = poses_[car];
    p.set = true;
    p.car = from.cars_[other], p.gt4 = from.gx_[other], p.own = from.extra_[other];
    p.emits.clear();
    for (const rules::TireEmit& e : from.emits_)
        if (e.car == from.cars_[other].index) p.emits.push_back(e);
}

void Session::take_pose(size_t car) {
    if (car >= poses_.size() || !poses_[car].set) return;
    Pose& p = poses_[car];
    p.set = false;
    const ex::Car old = cars_[car];
    ex::Car& c = cars_[car];
    c = p.car;
    c.index = old.index, c.ghost = old.ghost;
    c.laps = old.laps, c.lap_base = old.lap_base, c.best_lap = old.best_lap;
    c.finished = old.finished, c.rank = old.rank;
    c.hit_rumble = old.hit_rumble, c.f3e4 = old.f3e4;
    c.time_scale = old.time_scale;
    const rules::NearExtra near = gx_[car].near;
    const auto ended = gx_[car].phases.finished;
    gx_[car] = p.gt4;
    gx_[car].phases.finished = ended;
    rules::NearExtra& n = gx_[car].near; // (who is near it is this race's; the part that changes with speed its own)
    const rules::NearExtra part = n;
    n = near;
    n.speed_lo = part.speed_lo, n.speed_hi = part.speed_hi, n.speed_rate = part.speed_rate;
    n.speed_state = part.speed_state, n.speed_state2 = part.speed_state2, n.speed_part_state2 = part.speed_part_state2;
    Extra& x = extra_[car];
    for (size_t w = 0; w < 4; ++w) {
        x.kinds[w] = p.own.kinds[w], x.materials[w] = p.own.materials[w];
        if (!x.rest_set[w]) x.rest_drop[w] = p.own.rest_drop[w], x.rest_set[w] = p.own.rest_set[w];
    }
    for (rules::TireEmit& e : p.emits) {
        e.car = old.index;
        emits_.push_back(e);
    }
}

void Session::set_shown(size_t car, const Shown& s) {
    if (car < shown_.size()) shown_[car] = s;
}

void Session::set_ghost(size_t car, bool on) {
    if (car < cars_.size()) cars_[car].ghost = on ? 1 : 0;
}

Session::Given Session::given(size_t car) const {
    Given g;
    if (car >= cars_.size()) return g;
    g.line_heading = car < line_heading_.size() ? line_heading_[car] : std::nullopt;
    g.line_mode = gx_[car].input.driver_32;
    g.pit_flags = u8(cars_[car].x535 & ~0x10);
    return g;
}

void Session::give(size_t car, const Given& g) {
    if (car >= cars_.size()) return;
    if (car < line_heading_.size()) line_heading_[car] = g.line_heading;
    gx_[car].input.driver_32 = g.line_mode;
    set_pit_flags(car, g.pit_flags);
}

std::unique_ptr<Session> Session::solo(size_t car) const {
    if (car >= cars_.size() || prologue_) return nullptr;
    std::unique_ptr<Session> s(new Session());
    s->road_ = road_, s->ground_ = ground_, s->data_ = data_, s->walls_ = walls_;
    s->race_ = race_;
    s->cars_ = {cars_[car]};
    s->cars_[0].index = 0, s->cars_[0].ghost = 0;
    s->bodies_ = {bodies_[car]};
    s->bodies_[0].car = 0;
    s->bodies_[0].have_points = 0;
    for (collide::Point& q : s->bodies_[0].p) q.flags = 0;
    collide::pair_tables(s->bodies_);
    s->body_cars_.resize(1);
    s->extra_ = {extra_[car]};
    s->gx_ = {gx_[car]};
    s->layouts_ = {layouts_[car]};
    s->speed_tables_ = {speed_tables_[car]};
    s->driver_aids_ = {driver_aids_[car]};
    s->driver_grip_ = {driver_grip_[car]};
    s->aid_race_ = aid_race_, s->mood_tables_ = mood_tables_, s->hit_rules_ = hit_rules_;
    s->mail_.resize(1);
    if (car < wheel_options_.size()) s->wheel_options_ = {wheel_options_[car]};
    s->active_on_ = active_on_;
    s->hold_heading_ = {hold_heading_[car]};
    s->line_heading_ = {line_heading_[car]};
    s->tables_ = tables_, s->start_tables_ = start_tables_;
    s->start_counters_ = {start_counters_[car]};
    s->pace_kmh_ = {pace_kmh_[car]};
    s->gt4_ready_ = gt4_ready_, s->gt4_rules_ = gt4_rules_, s->japan_ = japan_, s->simplified_chinese_ = simplified_chinese_, s->pit_rule_ = pit_rule_;
    s->specs_ = {specs_[car]}, s->equipment_ = {equipment_[car]}, s->blocks_ = {blocks_[car]};
    s->states_ = {states_[car]};
    s->rng_ = rng_, s->random_state_ = random_state_;
    s->crossings_set_ = crossings_set_;
    if (car < back_.size()) s->back_ = {back_[car]};
    s->loose_ = loose_, s->course_kind_ = course_kind_, s->course_road_ = course_road_;
    s->steps_ = steps_;
    return s;
}

void Session::save(size_t i, Memory& m) const {
    if (i >= cars_.size()) return;
    m.car = cars_[i], m.gt4 = gx_[i], m.own = extra_[i], m.body = bodies_[i], m.mail = mail_[i];
    m.random = random_state_, m.countdown = countdown_, m.steps = steps_;
    if (i < blocks_.size()) m.block = blocks_[i];
}

void Session::restore(size_t i, const Memory& m) {
    if (i >= cars_.size()) return;
    cars_[i] = m.car, gx_[i] = m.gt4, extra_[i] = m.own, bodies_[i] = m.body, mail_[i] = m.mail;
    random_state_ = m.random, countdown_ = m.countdown, steps_ = m.steps;
    if (i < blocks_.size()) blocks_[i] = m.block;
}

void Session::apply_impulse(size_t car, float x, float z, float jx, float jz) {
    if (car >= cars_.size() || car >= bodies_.size()) return;
    ex::Car& c = cars_[car];
    const collide::Body& b = bodies_[car];
    const F rx = F(x) - c.pos.x, ry = F(-z) - c.pos.y, px(jx), py(-jz);
    c.vel.x = c.vel.x + (px * b.im);
    c.vel.y = c.vel.y + (py * b.im);
    c.yaw_rate = c.yaw_rate + (((rx * py) - (ry * px)) * b.ii);
}

void Session::settle_moved(size_t i, ex::Vec3 was) {
    if (i >= cars_.size()) return;
    ex::Car& c = cars_[i];
    const F dx = c.pos.x - was.x, dy = c.pos.y - was.y, dz = c.pos.z - was.z;
    rules::body_axes(c);
    rules::hub_offsets(c, layouts_[i]);
    if (dx == k0 && dy == k0 && dz == k0) return;
    // The wheels' ground points move with the car (until its next step asks the road again).
    for (size_t w = 0; w < 4; ++w) {
        ex::Ground& g = c.g[w];
        g.x = g.x + dx, g.z = g.z - dy, g.h = g.h + dz;
        if (!g.miss) g.height = g.height + dz;
        c.w[w].ground = c.w[w].ground + dz, c.w[w].ground0 = c.w[w].ground0 + dz;
    }
    c.ground_pos = {c.ground_pos.x + dx, c.ground_pos.y + dy, c.ground_pos.z + dz};
    // The collision step's hint: the road's triangle under wheel 0.
    GroundHit h;
    const F at[3] = {c.g[0].x, c.g[0].h + F::raw(0x40A00000), c.g[0].z};
    if (ground_->query(at, h)) c.road_seg = s32(u32(u16(gt3r::s16(h.cluster))) << 16 | u32(u16(h.triangle)));
}

} // namespace gt4r::sim
