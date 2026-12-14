#include <algorithm>
#include <cmath>
#include <set>

#include "geom.h"
#include "json.h"
#include "marble/marble.h"

namespace marble {

const char *to_string(SolidKind k) {
    switch (k) {
    case SolidKind::Deck: return "deck";
    case SolidKind::Wall: return "wall";
    case SolidKind::Floor: return "floor";
    case SolidKind::Frame: return "frame";
    }
    return "?";
}

const char *to_string(Material m) {
    switch (m) {
    case Material::Walnut: return "walnut";
    case Material::Oak: return "oak";
    case Material::Brass: return "brass";
    case Material::BrassFloor: return "brass_floor";
    }
    return "?";
}

namespace {

using json::Type;
using json::Value;

struct Ctx {
    std::string err;
    bool fail(const std::string &where, const std::string &msg) {
        if (err.empty()) err = where + ": " + msg;
        return false;
    }
};

bool get_num(Ctx &c, const Value &obj, const char *key, const std::string &where, float &out) {
    const Value *v = obj.get(key);
    if (!v) return c.fail(where, std::string("missing \"") + key + "\"");
    if (v->type != Type::Number) return c.fail(where + "." + key, std::string("expected a number, got ") + v->type_name());
    out = float(v->num);
    return true;
}

bool get_vec(Ctx &c, const Value &obj, const char *key, const std::string &where, int dim, float *out) {
    const Value *v = obj.get(key);
    std::string w = where + "." + key;
    if (!v) return c.fail(where, std::string("missing \"") + key + "\"");
    if (v->type != Type::Array) return c.fail(w, std::string("expected an array of ") + std::to_string(dim) + " numbers, got " + v->type_name());
    if (int(v->arr.size()) != dim) return c.fail(w, "expected " + std::to_string(dim) + " numbers, got " + std::to_string(v->arr.size()));
    for (int i = 0; i < dim; ++i) {
        if (v->arr[size_t(i)].type != Type::Number) return c.fail(w + "[" + std::to_string(i) + "]", "expected a number");
        out[i] = float(v->arr[size_t(i)].num);
    }
    return true;
}

bool get_str(Ctx &c, const Value &obj, const char *key, const std::string &where, std::string &out) {
    const Value *v = obj.get(key);
    if (!v) return c.fail(where, std::string("missing \"") + key + "\"");
    if (v->type != Type::String) return c.fail(where + "." + key, std::string("expected a string, got ") + v->type_name());
    out = v->str;
    return true;
}

const Value *get_obj(Ctx &c, const Value &obj, const char *key, const std::string &where) {
    const Value *v = obj.get(key);
    if (!v) { c.fail(where, std::string("missing \"") + key + "\""); return nullptr; }
    if (v->type != Type::Object) { c.fail(where + "." + key, std::string("expected an object, got ") + v->type_name()); return nullptr; }
    return v;
}

const Value *get_arr_opt(Ctx &c, const Value &obj, const char *key, const std::string &where, bool &ok) {
    ok = true;
    const Value *v = obj.get(key);
    if (!v) return nullptr;
    if (v->type != Type::Array) { ok = c.fail(where + "." + key, std::string("expected an array, got ") + v->type_name()); return nullptr; }
    return v;
}

bool finite3(const Vec3 &v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

std::string mm(double m) { return json::number_to_string(std::round(m * 1e5) / 100.0) + " mm"; }

// Holes of each solid, as pointer lists for the geometry queries.
std::vector<std::vector<const Hole *>> holes_per_solid(const Level &L) {
    std::vector<std::vector<const Hole *>> out(L.solids().size());
    for (const Hole &h : L.holes()) out[size_t(h.solid)].push_back(&h);
    return out;
}

// Validates one lift pad and resolves its landing deck. Uses Tuning{} defaults.
bool check_lift(const Level &L, const std::vector<std::vector<const Hole *>> &hp, Lift &lf, const std::string &w,
                std::string &err) {
    const Tuning T;
    const double r = L.ball_radius();
    const double hw = L.interior_width() * 0.5, hh = L.interior_height() * 0.5;
    const double z0 = L.floor_z() + r;
    auto overlaps = [&](geom::D3 p, double query, int &which, geom::SurfaceHit &hit) {
        for (size_t k = 0; k < L.solids().size(); ++k)
            if (geom::holed_box_query(L.solids()[k], hp[k].data(), int(hp[k].size()), p, query, hit)) {
                which = int(k);
                return true;
            }
        return false;
    };

    // 1. The pad: every ball position the trigger accepts must sit on the floor, inside the frame.
    std::vector<geom::D3> starts{{lf.pos.x, lf.pos.y, z0}};
    for (int k = 0; k < 8; ++k) {
        double a = k * 3.14159265358979323846 / 4;
        starts.push_back({lf.pos.x + lf.radius * std::cos(a), lf.pos.y + lf.radius * std::sin(a), z0});
    }
    for (const geom::D3 &p : starts) {
        if (std::fabs(p.x) > hw - r + 1e-6 || std::fabs(p.y) > hh - r + 1e-6) {
            err = w + ": the pad (radius " + mm(lf.radius) + ") puts the ball outside the frame";
            return false;
        }
        int k;
        geom::SurfaceHit hit;
        if (overlaps(p, r - 1e-5, k, hit)) {
            err = w + ": a ball resting on the pad overlaps solid \"" + L.solids()[size_t(k)].id + "\" (pads go on the open floor)";
            return false;
        }
    }

    // 2. The landing: on top of a deck solid, at least r + margin from any hole or edge.
    int best = -1;
    double top = -1e9;
    for (size_t k = 0; k < L.solids().size(); ++k) {
        const Solid &so = L.solids()[k];
        if (so.max.z > top && so.max.z + 2 * r <= L.lid_z() + 1e-6 &&
            geom::in_region(so, hp[k].data(), int(hp[k].size()), {lf.to.x, lf.to.y}, 0)) {
            best = int(k);
            top = so.max.z;
        }
    }
    if (best < 0) {
        err = w + ": `to` (" + json::number_to_string(lf.to.x) + ", " + json::number_to_string(lf.to.y) + ") is not on top of any solid";
        return false;
    }
    lf.to_solid = best;
    lf.to_z = float(top);
    const geom::D3 p1{lf.to.x, lf.to.y, top + r};
    double ring = r + T.lift_landing_margin;
    for (int k = 0; k < 16; ++k) {
        double a = k * 3.14159265358979323846 / 8;
        geom::D2 q{lf.to.x + ring * std::cos(a), lf.to.y + ring * std::sin(a)};
        bool ok = false;
        for (size_t j = 0; j < L.solids().size() && !ok; ++j)
            ok = std::fabs(L.solids()[j].max.z - top) < 1e-5 && geom::in_region(L.solids()[j], hp[j].data(), int(hp[j].size()), q, 0);
        if (!ok) {
            err = w + ": `to` must be at least ball radius + " + mm(T.lift_landing_margin) + " (" + mm(ring) +
                  ") from any hole or edge of the deck it lands on";
            return false;
        }
    }
    {
        int k;
        geom::SurfaceHit hit;
        if (overlaps(p1, r - 1e-5, k, hit)) {
            err = w + ": a ball landing at `to` overlaps solid \"" + L.solids()[size_t(k)].id + "\"";
            return false;
        }
    }

    // 3. The arc: apex under the lid, and clear of every solid along the way.
    const double apex = L.lid_z() - 2 * r - T.lift_lid_margin;
    if (!(apex > p1.z + 1e-4) || !(apex > z0)) {
        err = w + ": the lid is too low: the arc apex would be " + mm(apex) + " (lid_z - ball diameter - " +
              mm(T.lift_lid_margin) + "), which must be above the landing height " + mm(p1.z);
        return false;
    }
    const double g = 9.81;
    for (size_t si = 0; si < starts.size(); ++si) {
        geom::D3 v0;
        double Tf;
        geom::lift_arc(starts[si], p1, apex, g, v0, Tf);
        const int N = 400;
        for (int i = 1; i <= N; ++i) {
            geom::D3 p = geom::arc_point(starts[si], v0, g, Tf * i / N);
            if (std::fabs(p.x) > hw - r + 1e-6 || std::fabs(p.y) > hh - r + 1e-6) {
                err = w + ": the arc leaves the frame";
                return false;
            }
            for (size_t k = 0; k < L.solids().size(); ++k) {
                geom::SurfaceHit hit;
                if (!geom::holed_box_query(L.solids()[k], hp[k].data(), int(hp[k].size()), p, r + T.lift_clearance, hit)) continue;
                // Coming down onto the top face of the landing deck is the landing itself.
                if (int(k) == best && hit.normal.z > 0.999 && i > N / 2) continue;
                err = w + ": the arc from the pad " + (si == 0 ? std::string("centre") : std::string("edge")) +
                      " passes within " + mm(hit.dist - r) + " of solid \"" + L.solids()[k].id + "\" at (" +
                      json::number_to_string(std::round(p.x * 1e4) / 1e4) + ", " + json::number_to_string(std::round(p.y * 1e4) / 1e4) +
                      ", " + json::number_to_string(std::round(p.z * 1e4) / 1e4) + "); it needs " + mm(T.lift_clearance) +
                      ". The hole above the pad must clear the whole pad by ball radius + " + mm(T.lift_clearance) +
                      ", allowing for the arc drifting toward `to` as it rises";
                return false;
            }
        }
    }
    return true;
}

}  // namespace

bool load_level(const char *text, size_t len, Level &out, std::string &err) {
    Value root;
    std::string perr;
    if (!json::parse(text, len, root, perr)) { err = "JSON syntax error at " + perr; return false; }
    Ctx c;
    Level L;
    const std::string R = "level";
    if (root.type != Type::Object) { err = "level: top-level JSON value must be an object"; return false; }

    if (const Value *nm = root.get("name")) {
        if (nm->type != Type::String) { err = "level.name: expected a string"; return false; }
        L.name_ = nm->str;
    }

    const Value *in = get_obj(c, root, "interior", R);
    if (!in) { err = c.err; return false; }
    if (!get_num(c, *in, "width", R + ".interior", L.width_) || !get_num(c, *in, "height", R + ".interior", L.height_) ||
        !get_num(c, root, "floor_z", R, L.floor_z_) || !get_num(c, root, "lid_z", R, L.lid_z_)) {
        err = c.err;
        return false;
    }
    if (!(L.width_ > 0) || !(L.height_ > 0)) { err = "level.interior: width and height must be > 0"; return false; }
    if (!(L.lid_z_ > L.floor_z_)) { err = "level: lid_z must be greater than floor_z"; return false; }

    const Value *ball = get_obj(c, root, "ball", R);
    if (!ball) { err = c.err; return false; }
    float st[3];
    if (!get_num(c, *ball, "radius", R + ".ball", L.ball_radius_) || !get_vec(c, *ball, "start", R + ".ball", 3, st)) {
        err = c.err;
        return false;
    }
    L.ball_start_ = {st[0], st[1], st[2]};
    if (!(L.ball_radius_ > 0) || L.ball_radius_ > 0.05f) { err = "level.ball.radius: must be in (0, 0.05] m"; return false; }

    const float hw = L.width_ * 0.5f, hh = L.height_ * 0.5f;
    const float tol = 0.001f;   // 1 mm slack for solids touching the frame

    bool ok;
    std::set<std::string> ids;
    if (const Value *sv = get_arr_opt(c, root, "solids", R, ok)) {
        for (size_t i = 0; i < sv->arr.size(); ++i) {
            const Value &s = sv->arr[i];
            std::string w = R + ".solids[" + std::to_string(i) + "]";
            if (s.type != Type::Object) { err = w + ": expected an object"; return false; }
            Solid so;
            std::string kind, mat;
            float mn[3], mx[3];
            if (!get_str(c, s, "id", w, so.id) || !get_str(c, s, "kind", w, kind) || !get_str(c, s, "material", w, mat) ||
                !get_vec(c, s, "min", w, 3, mn) || !get_vec(c, s, "max", w, 3, mx)) {
                err = c.err;
                return false;
            }
            w += " (\"" + so.id + "\")";
            if (so.id.empty()) { err = w + ": id must not be empty"; return false; }
            if (!ids.insert(so.id).second) { err = w + ": duplicate solid id"; return false; }
            if (kind == "deck") so.kind = SolidKind::Deck;
            else if (kind == "wall") so.kind = SolidKind::Wall;
            else if (kind == "floor") so.kind = SolidKind::Floor;
            else if (kind == "frame") so.kind = SolidKind::Frame;
            else { err = w + ": unknown kind \"" + kind + "\" (deck, wall, floor, frame)"; return false; }
            if (mat == "walnut") so.material = Material::Walnut;
            else if (mat == "oak") so.material = Material::Oak;
            else if (mat == "brass") so.material = Material::Brass;
            else if (mat == "brass_floor") so.material = Material::BrassFloor;
            else { err = w + ": unknown material \"" + mat + "\" (walnut, oak, brass, brass_floor)"; return false; }
            so.min = {mn[0], mn[1], mn[2]};
            so.max = {mx[0], mx[1], mx[2]};
            if (!(mn[0] < mx[0] && mn[1] < mx[1] && mn[2] < mx[2])) { err = w + ": min must be < max on every axis"; return false; }
            if (mn[0] < -hw - tol || mx[0] > hw + tol || mn[1] < -hh - tol || mx[1] > hh + tol ||
                mn[2] < L.floor_z_ - tol || mx[2] > L.lid_z_ + tol) {
                err = w + ": extends outside the interior (x +-" + json::number_to_string(hw) + ", y +-" +
                      json::number_to_string(hh) + ", z floor_z..lid_z)";
                return false;
            }
            L.solids_.push_back(so);
        }
    } else if (!ok) { err = c.err; return false; }

    if (const Value *hv = get_arr_opt(c, root, "holes", R, ok)) {
        for (size_t i = 0; i < hv->arr.size(); ++i) {
            const Value &h = hv->arr[i];
            std::string w = R + ".holes[" + std::to_string(i) + "]";
            if (h.type != Type::Object) { err = w + ": expected an object"; return false; }
            std::string sid, shape;
            if (!get_str(c, h, "solid", w, sid) || !get_str(c, h, "shape", w, shape)) { err = c.err; return false; }
            Hole ho{};
            ho.solid = -1;
            for (size_t k = 0; k < L.solids_.size(); ++k)
                if (L.solids_[k].id == sid) ho.solid = int(k);
            if (ho.solid < 0) { err = w + ": references unknown solid \"" + sid + "\""; return false; }
            if (shape == "circle") {
                float cc[2];
                if (!get_vec(c, h, "center", w, 2, cc) || !get_num(c, h, "radius", w, ho.radius)) { err = c.err; return false; }
                if (!(ho.radius > 0)) { err = w + ": radius must be > 0"; return false; }
                ho.shape = HoleShape::Circle;
                ho.center = {cc[0], cc[1]};
                ho.min = {cc[0] - ho.radius, cc[1] - ho.radius};
                ho.max = {cc[0] + ho.radius, cc[1] + ho.radius};
            } else if (shape == "rect") {
                float a[2], b[2];
                if (!get_vec(c, h, "min", w, 2, a) || !get_vec(c, h, "max", w, 2, b)) { err = c.err; return false; }
                if (!(a[0] < b[0] && a[1] < b[1])) { err = w + ": min must be < max"; return false; }
                ho.shape = HoleShape::Rect;
                ho.min = {a[0], a[1]};
                ho.max = {b[0], b[1]};
                ho.center = {(a[0] + b[0]) * 0.5f, (a[1] + b[1]) * 0.5f};
                ho.radius = 0;
            } else {
                err = w + ": unknown shape \"" + shape + "\" (circle, rect)";
                return false;
            }
            const Solid &so = L.solids_[size_t(ho.solid)];
            if (ho.max.x <= so.min.x || ho.min.x >= so.max.x || ho.max.y <= so.min.y || ho.min.y >= so.max.y) {
                err = w + ": does not overlap solid \"" + sid + "\" in x/y";
                return false;
            }
            L.holes_.push_back(ho);
        }
    } else if (!ok) { err = c.err; return false; }

    std::set<std::string> gids;
    if (const Value *gv = get_arr_opt(c, root, "gems", R, ok)) {
        for (size_t i = 0; i < gv->arr.size(); ++i) {
            const Value &g = gv->arr[i];
            std::string w = R + ".gems[" + std::to_string(i) + "]";
            if (g.type != Type::Object) { err = w + ": expected an object"; return false; }
            Gem ge;
            float p[3];
            if (!get_str(c, g, "id", w, ge.id) || !get_vec(c, g, "pos", w, 3, p) || !get_num(c, g, "radius", w, ge.radius)) {
                err = c.err;
                return false;
            }
            if (!gids.insert(ge.id).second) { err = w + ": duplicate gem id \"" + ge.id + "\""; return false; }
            if (!(ge.radius > 0)) { err = w + ": radius must be > 0"; return false; }
            ge.pos = {p[0], p[1], p[2]};
            if (std::fabs(p[0]) > hw || std::fabs(p[1]) > hh || p[2] < L.floor_z_ || p[2] > L.lid_z_) {
                err = w + ": position is outside the interior";
                return false;
            }
            L.gems_.push_back(ge);
        }
    } else if (!ok) { err = c.err; return false; }

    if (const Value *ev = root.get("exit")) {
        std::string w = R + ".exit";
        if (ev->type != Type::Object) { err = w + ": expected an object"; return false; }
        float p[3];
        if (!get_vec(c, *ev, "pos", w, 3, p) || !get_num(c, *ev, "radius", w, L.exit_.radius)) { err = c.err; return false; }
        if (!(L.exit_.radius > 0)) { err = w + ": radius must be > 0"; return false; }
        L.exit_.pos = {p[0], p[1], p[2]};
        if (std::fabs(p[0]) > hw || std::fabs(p[1]) > hh || p[2] < L.floor_z_ - tol || p[2] > L.lid_z_) {
            err = w + ": position is outside the interior";
            return false;
        }
        L.has_exit_ = true;
    }

    // Ball start: inside the frame and not inside any solid.
    const float r = L.ball_radius_;
    const Vec3 bc = L.ball_start_center();
    if (!finite3(bc)) { err = "level.ball.start: not finite"; return false; }
    const float ptol = 0.0002f;   // 0.2 mm
    if (bc.x - r < -hw - ptol || bc.x + r > hw + ptol || bc.y - r < -hh - ptol || bc.y + r > hh + ptol ||
        bc.z - r < L.floor_z_ - ptol || bc.z + r > L.lid_z_ + ptol) {
        err = "level.ball.start: the ball (radius " + json::number_to_string(r) + ") does not fit inside the frame at this position";
        return false;
    }
    std::vector<const Hole *> hp;
    for (size_t k = 0; k < L.solids_.size(); ++k) {
        hp.clear();
        for (const Hole &h : L.holes_)
            if (h.solid == int(k)) hp.push_back(&h);
        geom::SurfaceHit hit;
        if (geom::holed_box_query(L.solids_[k], hp.data(), int(hp.size()), geom::D3(bc), r - ptol, hit)) {
            err = "level.ball.start: the ball overlaps solid \"" + L.solids_[k].id + "\" by " +
                  json::number_to_string((r - hit.dist) * 1000.0) + " mm (start is the ball's lowest point)";
            return false;
        }
    }

    if (const Value *lv = get_arr_opt(c, root, "lifts", R, ok)) {
        auto hp = holes_per_solid(L);
        std::set<std::string> lids;
        for (size_t i = 0; i < lv->arr.size(); ++i) {
            const Value &v = lv->arr[i];
            std::string w = R + ".lifts[" + std::to_string(i) + "]";
            if (v.type != Type::Object) { err = w + ": expected an object"; return false; }
            Lift lf{};
            float p[2], t[2];
            if (!get_str(c, v, "id", w, lf.id) || !get_vec(c, v, "pos", w, 2, p) || !get_num(c, v, "radius", w, lf.radius) ||
                !get_vec(c, v, "to", w, 2, t)) {
                err = c.err;
                return false;
            }
            w += " (\"" + lf.id + "\")";
            if (lf.id.empty()) { err = w + ": id must not be empty"; return false; }
            if (!lids.insert(lf.id).second) { err = w + ": duplicate lift id"; return false; }
            if (!(lf.radius > 0) || !(lf.radius < 0.05f)) { err = w + ": radius must be in (0, 0.05) m"; return false; }
            if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(t[0]) || !std::isfinite(t[1])) {
                err = w + ": pos and to must be finite";
                return false;
            }
            lf.pos = {p[0], p[1]};
            lf.to = {t[0], t[1]};
            lf.capture_radius = Tuning().lift_capture_radius;
            if (const Value *cr = v.get("capture_radius")) {
                if (cr->type != Type::Number || !(cr->num > 0) || !(cr->num < 0.05)) {
                    err = w + ".capture_radius: expected a number in (0, 0.05) m";
                    return false;
                }
                lf.capture_radius = float(cr->num);
            }
            if (!check_lift(L, hp, lf, w, err)) return false;
            // The detent must not pull through a floor wall: a ball on the far side of a wall is at
            // least (distance to the wall + ball radius) from the pad, so clamp to that.
            {
                double dmin = 1e9;
                const double r = L.ball_radius();
                for (const Solid &so : L.solids()) {
                    if (so.min.z > L.floor_z() + 2 * r || so.max.z < L.floor_z()) continue;   // not in the floor layer
                    double cx = std::clamp(double(lf.pos.x), double(so.min.x), double(so.max.x));
                    double cy = std::clamp(double(lf.pos.y), double(so.min.y), double(so.max.y));
                    dmin = std::min(dmin, std::hypot(lf.pos.x - cx, lf.pos.y - cy));
                }
                lf.capture_radius = float(std::max(double(lf.radius), std::min(double(lf.capture_radius), dmin + r)));
            }
            L.lifts_.push_back(lf);
        }
    } else if (!ok) { err = c.err; return false; }

    L.valid_ = true;
    out = std::move(L);
    err.clear();
    return true;
}

std::string save_level(const Level &L) {
    using json::number_to_string;
    using json::quote;
    auto v3 = [](Vec3 v) {
        return "[" + number_to_string(v.x) + ", " + number_to_string(v.y) + ", " + number_to_string(v.z) + "]";
    };
    auto v2 = [](Vec2 v) { return "[" + number_to_string(v.x) + ", " + number_to_string(v.y) + "]"; };
    std::string o = "{\n";
    o += "  \"name\": " + quote(L.name()) + ",\n";
    o += "  \"interior\": { \"width\": " + number_to_string(L.interior_width()) + ", \"height\": " +
         number_to_string(L.interior_height()) + " },\n";
    o += "  \"floor_z\": " + number_to_string(L.floor_z()) + ",\n";
    o += "  \"lid_z\": " + number_to_string(L.lid_z()) + ",\n";
    o += "  \"ball\": { \"radius\": " + number_to_string(L.ball_radius()) + ", \"start\": " + v3(L.ball_start()) + " },\n";
    o += "  \"solids\": [";
    for (size_t i = 0; i < L.solids().size(); ++i) {
        const Solid &s = L.solids()[i];
        o += (i ? ",\n    " : "\n    ");
        o += "{ \"id\": " + quote(s.id) + ", \"kind\": \"" + to_string(s.kind) + "\", \"material\": \"" +
             to_string(s.material) + "\", \"min\": " + v3(s.min) + ", \"max\": " + v3(s.max) + " }";
    }
    o += "\n  ],\n  \"holes\": [";
    for (size_t i = 0; i < L.holes().size(); ++i) {
        const Hole &h = L.holes()[i];
        o += (i ? ",\n    " : "\n    ");
        o += "{ \"solid\": " + quote(L.solids()[size_t(h.solid)].id) + ", ";
        if (h.shape == HoleShape::Circle)
            o += "\"shape\": \"circle\", \"center\": " + v2(h.center) + ", \"radius\": " + number_to_string(h.radius) + " }";
        else
            o += "\"shape\": \"rect\", \"min\": " + v2(h.min) + ", \"max\": " + v2(h.max) + " }";
    }
    o += "\n  ],\n  \"gems\": [";
    for (size_t i = 0; i < L.gems().size(); ++i) {
        const Gem &g = L.gems()[i];
        o += (i ? ",\n    " : "\n    ");
        o += "{ \"id\": " + quote(g.id) + ", \"pos\": " + v3(g.pos) + ", \"radius\": " + number_to_string(g.radius) + " }";
    }
    o += "\n  ]";
    if (L.has_exit())
        o += ",\n  \"exit\": { \"pos\": " + v3(L.exit().pos) + ", \"radius\": " + number_to_string(L.exit().radius) + " }";
    if (!L.lifts().empty()) {
        o += ",\n  \"lifts\": [";
        for (size_t i = 0; i < L.lifts().size(); ++i) {
            const Lift &l = L.lifts()[i];
            o += (i ? ",\n    " : "\n    ");
            o += "{ \"id\": " + quote(l.id) + ", \"pos\": " + v2(l.pos) + ", \"radius\": " + number_to_string(l.radius) +
                 ", \"to\": " + v2(l.to);
            if (l.capture_radius != Tuning().lift_capture_radius) o += ", \"capture_radius\": " + number_to_string(l.capture_radius);
            o += " }";
        }
        o += "\n  ]";
    }
    o += "\n}\n";
    return o;
}

}  // namespace marble
