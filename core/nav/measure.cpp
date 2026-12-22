// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/measure.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRad = kPi / 180;
constexpr size_t kMaxViewports = 1024;
constexpr size_t kMaxPoints = 4096;

bool numbers(Document& doc, const Obj* o, std::vector<double>& out, size_t max = kMaxPoints) {
    out.clear();
    if (!o) return false;
    const Obj v = doc.resolve(*o);
    if (v.t != ObjType::Arr) return false;
    for (const Obj& e : v.a->v) {
        const Obj n = doc.resolve(e);
        if (!n.isNum() || !std::isfinite(n.num()) || out.size() >= max) return false;
        out.push_back(n.num());
    }
    return true;
}

std::string text(Document& doc, const Obj* o) {
    if (!o) return {};
    const Obj v = doc.resolve(*o);
    if (v.t == ObjType::Name) return nameString(v.str());
    return textString(v);
}

// The first number format of an array of them (12.9.2, table 267).
ScaleUnit firstUnit(Document& doc, const Dict* m, const char* key) {
    ScaleUnit u;
    const Obj* o = m->get(key);
    if (!o) return u;
    const Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr || a.a->v.empty()) return u;
    const Dict* nf = doc.dictOf(a.a->v[0]);
    if (!nf) return u;
    u.label = text(doc, nf->get("U"));
    if (const Obj* c = nf->get("C")) {
        const Obj v = doc.resolve(*c);
        if (v.isNum() && std::isfinite(v.num()) && v.num() > 0) u.factor = v.num();
    }
    return u;
}

bool solve3(double m[3][4]) {  // Gauss-Jordan on a 3x3 system with its right-hand side in column 3
    for (int c = 0; c < 3; ++c) {
        int p = c;
        for (int r = c + 1; r < 3; ++r)
            if (std::fabs(m[r][c]) > std::fabs(m[p][c])) p = r;
        if (std::fabs(m[p][c]) < 1e-15) return false;
        std::swap(m[p], m[c]);
        for (int r = 0; r < 3; ++r) {
            if (r == c) continue;
            const double k = m[r][c] / m[c][c];
            for (int j = c; j < 4; ++j) m[r][j] -= k * m[c][j];
        }
    }
    for (int r = 0; r < 3; ++r) m[r][3] /= m[r][r];
    return true;
}

// Least squares u, v -> lat, lon (affine): lat = a0 u + a1 v + a2, lon = a3 u + a4 v + a5.
bool fitAffine(const std::vector<double>& l, const std::vector<double>& g, double out[6]) {
    const size_t n = l.size() / 2;
    if (n < 3) return false;
    for (int k = 0; k < 2; ++k) {
        double m[3][4] = {};
        for (size_t i = 0; i < n; ++i) {
            const double r[3] = {l[2 * i], l[2 * i + 1], 1};
            for (int a = 0; a < 3; ++a) {
                for (int b = 0; b < 3; ++b) m[a][b] += r[a] * r[b];
                m[a][3] += r[a] * g[2 * i + k];
            }
        }
        if (!solve3(m)) return false;
        for (int a = 0; a < 3; ++a) out[3 * k + a] = m[a][3];
    }
    return true;
}

// Bilinear quad q (4 points in order around it): s, t in [0, 1] -> point.
void bilinear(const double* q, double s, double t, double& x, double& y) {
    x = (1 - s) * (1 - t) * q[0] + s * (1 - t) * q[2] + s * t * q[4] + (1 - s) * t * q[6];
    y = (1 - s) * (1 - t) * q[1] + s * (1 - t) * q[3] + s * t * q[5] + (1 - s) * t * q[7];
}

// The s, t of the point x, y of quad q (Newton; also outside the quad).
bool unbilinear(const double* q, double x, double y, double& s, double& t) {
    s = t = 0.5;
    for (int it = 0; it < 50; ++it) {
        double fx, fy;
        bilinear(q, s, t, fx, fy);
        fx -= x, fy -= y;
        const double xs = (1 - t) * (q[2] - q[0]) + t * (q[4] - q[6]), ys = (1 - t) * (q[3] - q[1]) + t * (q[5] - q[7]);
        const double xt = (1 - s) * (q[6] - q[0]) + s * (q[4] - q[2]), yt = (1 - s) * (q[7] - q[1]) + s * (q[5] - q[3]);
        const double det = xs * yt - xt * ys;
        if (std::fabs(det) < 1e-300) return false;
        const double ds = (fx * yt - fy * xt) / det, dt = (fy * xs - fx * ys) / det;
        s -= ds, t -= dt;
        if (std::fabs(ds) + std::fabs(dt) < 1e-14) return std::isfinite(s) && std::isfinite(t);
    }
    return std::isfinite(s) && std::isfinite(t);
}

// The 4 points go around the quad: the diagonals cross.
bool inOrder(const double* q) {
    auto cross = [](double ax, double ay, double bx, double by) { return ax * by - ay * bx; };
    const double d1 = cross(q[4] - q[0], q[5] - q[1], q[2] - q[0], q[3] - q[1]);
    const double d2 = cross(q[4] - q[0], q[5] - q[1], q[6] - q[0], q[7] - q[1]);
    const double d3 = cross(q[6] - q[2], q[7] - q[3], q[0] - q[2], q[1] - q[3]);
    const double d4 = cross(q[6] - q[2], q[7] - q[3], q[4] - q[2], q[5] - q[3]);
    return d1 * d2 < 0 && d3 * d4 < 0;
}

// SPHEROID["name", a, 1/f] (or ELLIPSOID[…]) in WKT.
void wktEllipsoid(const std::string& wkt, double& a, double& f) {
    std::string up(wkt);
    for (char& c : up) c = char(std::toupper(static_cast<unsigned char>(c)));
    size_t p = up.find("SPHEROID[");
    if (p == std::string::npos) p = up.find("ELLIPSOID[");
    if (p == std::string::npos) return;
    p = up.find(',', p);
    if (p == std::string::npos) return;
    const char* s = wkt.c_str() + p + 1;
    char* e = nullptr;
    const double ma = std::strtod(s, &e);
    if (!e || *e != ',') return;
    const double inv = std::strtod(e + 1, nullptr);
    if (!(ma > 1e6 && ma < 1e7)) return;
    a = ma;
    f = inv > 0 ? 1 / inv : 0;
}

void readGeo(Document& doc, const Dict* m, GeoMap& g) {
    std::vector<double> l, p;
    numbers(doc, m->get("LPTS"), l);
    numbers(doc, m->get("GPTS"), p);
    if (l.size() != p.size() || l.size() < 6 || l.size() % 2) return;
    g.lpts = l, g.gpts = p;
    if (numbers(doc, m->get("Bounds"), g.bounds) && (g.bounds.size() < 6 || g.bounds.size() % 2)) g.bounds.clear();
    g.quad = l.size() == 8 && inOrder(l.data()) && inOrder(p.data());
    if (!g.quad && !fitAffine(l, p, g.affine)) g.lpts.clear();
    if (const Dict* gcs = doc.dictOf(m->get("GCS") ? *m->get("GCS") : Obj{})) {
        const std::string wkt = text(doc, gcs->get("WKT"));
        if (!wkt.empty()) {
            g.crs = wkt;
            wktEllipsoid(wkt, g.a, g.f);
        } else if (const Obj* e = gcs->get("EPSG")) {
            const Obj v = doc.resolve(*e);
            if (v.isNum()) g.crs = "EPSG:" + std::to_string(long(v.num()));
        }
    }
    if (const Obj* pdu = m->get("PDU")) {
        const Obj v = doc.resolve(*pdu);
        if (v.t == ObjType::Arr && v.a->v.size() >= 2) {
            const std::string lu = text(doc, &v.a->v[0]), au = text(doc, &v.a->v[1]);
            if (lengthUnitMetres(lu) > 0) g.lengthUnit = lu;
            if (areaUnitSquareMetres(au) > 0) g.areaUnit = au;
        }
    }
}

}  // namespace

bool GeoMap::toGeo(double u, double v, double& lat, double& lon) const {
    if (lpts.empty()) return false;
    if (quad) {
        double s, t;
        if (!unbilinear(lpts.data(), u, v, s, t)) return false;
        bilinear(gpts.data(), s, t, lat, lon);
    } else {
        lat = affine[0] * u + affine[1] * v + affine[2];
        lon = affine[3] * u + affine[4] * v + affine[5];
    }
    return std::isfinite(lat) && std::isfinite(lon);
}

bool GeoMap::fromGeo(double lat, double lon, double& u, double& v) const {
    if (lpts.empty()) return false;
    if (quad) {
        double s, t;
        if (!unbilinear(gpts.data(), lat, lon, s, t)) return false;
        bilinear(lpts.data(), s, t, u, v);
    } else {
        const double det = affine[0] * affine[4] - affine[1] * affine[3];
        if (std::fabs(det) < 1e-300) return false;
        const double dl = lat - affine[2], dn = lon - affine[5];
        u = (dl * affine[4] - dn * affine[1]) / det;
        v = (dn * affine[0] - dl * affine[3]) / det;
    }
    return std::isfinite(u) && std::isfinite(v);
}

bool GeoMap::inBounds(double u, double v) const {
    if (bounds.empty()) return true;
    const size_t n = bounds.size() / 2;
    bool in = false;
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = bounds[2 * i], yi = bounds[2 * i + 1], xj = bounds[2 * j], yj = bounds[2 * j + 1];
        if ((yi > v) != (yj > v) && u < (xj - xi) * (v - yi) / (yj - yi) + xi) in = !in;
    }
    if (in) return true;
    // on the outline (within a hair): inside
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = bounds[2 * i], yi = bounds[2 * i + 1], xj = bounds[2 * j], yj = bounds[2 * j + 1];
        const double dx = xj - xi, dy = yj - yi, l = dx * dx + dy * dy;
        const double t = l > 0 ? std::clamp(((u - xi) * dx + (v - yi) * dy) / l, 0.0, 1.0) : 0;
        if (std::hypot(u - (xi + t * dx), v - (yi + t * dy)) < 1e-9) return true;
    }
    return false;
}

bool MeasureViewport::contains(double px, double py) const {
    return px >= std::min(bbox[0], bbox[2]) && px <= std::max(bbox[0], bbox[2]) && py >= std::min(bbox[1], bbox[3]) &&
           py <= std::max(bbox[1], bbox[3]);
}

void MeasureViewport::unit(double px, double py, double& u, double& v) const {
    u = (px - bbox[0]) / (bbox[2] - bbox[0]);
    v = (py - bbox[1]) / (bbox[3] - bbox[1]);
}

void MeasureViewport::page(double u, double v, double& px, double& py) const {
    px = bbox[0] + u * (bbox[2] - bbox[0]);
    py = bbox[1] + v * (bbox[3] - bbox[1]);
}

std::vector<MeasureViewport> readViewports(Document& doc, const Dict* page) {
    std::vector<MeasureViewport> out;
    const Obj* o = page ? page->get("VP") : nullptr;
    if (!o) return out;
    const Obj arr = doc.resolve(*o);
    if (arr.t != ObjType::Arr) return out;
    for (const Obj& e : arr.a->v) {
        if (out.size() >= kMaxViewports) break;
        const Dict* d = doc.dictOf(e);
        if (!d) continue;
        MeasureViewport vp;
        std::vector<double> b;
        if (!numbers(doc, d->get("BBox"), b) || b.size() != 4 || b[0] == b[2] || b[1] == b[3]) continue;
        std::copy(b.begin(), b.end(), vp.bbox);
        vp.name = text(doc, d->get("Name"));
        if (const Dict* m = doc.dictOf(d->get("Measure") ? *d->get("Measure") : Obj{})) {
            const Obj* st = m->get("Subtype");
            const std::string sub = st ? text(doc, st) : "RL";
            if (sub == "RL") {
                vp.ratio = text(doc, m->get("R"));
                vp.x = firstUnit(doc, m, "X");
                vp.y = firstUnit(doc, m, "Y");
                vp.distance = firstUnit(doc, m, "D");
                vp.area = firstUnit(doc, m, "A");
                if (const Obj* c = m->get("CYX")) {
                    const Obj v = doc.resolve(*c);
                    if (v.isNum() && std::isfinite(v.num()) && v.num() > 0) vp.cyx = v.num();
                }
                std::vector<double> org;
                if (numbers(doc, m->get("O"), org) && org.size() == 2) vp.origin[0] = org[0], vp.origin[1] = org[1];
                if (vp.x.factor > 0) {
                    if (vp.distance.factor <= 0) vp.distance = vp.x;
                    if (vp.area.factor <= 0) vp.area = {vp.x.label.empty() ? "" : vp.x.label + "\xc2\xb2", vp.x.factor * vp.x.factor};
                    vp.kind = MeasureViewport::Scale;
                }
            } else if (sub == "GEO") {
                readGeo(doc, m, vp.geo);
                if (!vp.geo.lpts.empty()) vp.kind = MeasureViewport::Geo;
            }
        }
        out.push_back(std::move(vp));
    }
    return out;
}

int viewportAt(const std::vector<MeasureViewport>& vps, double x, double y) {
    for (size_t i = vps.size(); i-- > 0;)
        if (vps[i].contains(x, y)) return int(i);
    return -1;
}

double geodesicDistance(double lat1, double lon1, double lat2, double lon2, double a, double f) {
    // Vincenty's inverse formula; the sphere's great circle when it does not converge (nearly antipodal points).
    const double b = a * (1 - f);
    const double L = (lon2 - lon1) * kRad;
    const double U1 = std::atan((1 - f) * std::tan(lat1 * kRad)), U2 = std::atan((1 - f) * std::tan(lat2 * kRad));
    const double sinU1 = std::sin(U1), cosU1 = std::cos(U1), sinU2 = std::sin(U2), cosU2 = std::cos(U2);
    double lambda = L, sinSigma = 0, cosSigma = 0, sigma = 0, cos2Alpha = 0, cos2SigmaM = 0;
    for (int it = 0; it < 200; ++it) {
        const double sinL = std::sin(lambda), cosL = std::cos(lambda);
        sinSigma = std::sqrt((cosU2 * sinL) * (cosU2 * sinL) +
                             (cosU1 * sinU2 - sinU1 * cosU2 * cosL) * (cosU1 * sinU2 - sinU1 * cosU2 * cosL));
        if (sinSigma == 0) return 0;
        cosSigma = sinU1 * sinU2 + cosU1 * cosU2 * cosL;
        sigma = std::atan2(sinSigma, cosSigma);
        const double sinAlpha = cosU1 * cosU2 * sinL / sinSigma;
        cos2Alpha = 1 - sinAlpha * sinAlpha;
        cos2SigmaM = cos2Alpha != 0 ? cosSigma - 2 * sinU1 * sinU2 / cos2Alpha : 0;
        const double C = f / 16 * cos2Alpha * (4 + f * (4 - 3 * cos2Alpha));
        const double prev = lambda;
        lambda = L + (1 - C) * f * sinAlpha *
                         (sigma + C * sinSigma * (cos2SigmaM + C * cosSigma * (-1 + 2 * cos2SigmaM * cos2SigmaM)));
        if (std::fabs(lambda - prev) < 1e-12) {
            const double u2 = cos2Alpha * (a * a - b * b) / (b * b);
            const double A = 1 + u2 / 16384 * (4096 + u2 * (-768 + u2 * (320 - 175 * u2)));
            const double B = u2 / 1024 * (256 + u2 * (-128 + u2 * (74 - 47 * u2)));
            const double dSigma =
                B * sinSigma *
                (cos2SigmaM + B / 4 * (cosSigma * (-1 + 2 * cos2SigmaM * cos2SigmaM) -
                                       B / 6 * cos2SigmaM * (-3 + 4 * sinSigma * sinSigma) * (-3 + 4 * cos2SigmaM * cos2SigmaM)));
            return b * A * (sigma - dSigma);
        }
    }
    const double R = (2 * a + b) / 3;
    const double p1 = lat1 * kRad, p2 = lat2 * kRad, dp = p2 - p1, dl = (lon2 - lon1) * kRad;
    const double h = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
    return 2 * R * std::asin(std::min(1.0, std::sqrt(h)));
}

double geodesicArea(const std::vector<double>& ll, double a, double f) {
    // The ellipsoid onto its authalic sphere (equal area), then the polygon's spherical excess there.
    const size_t n = ll.size() / 2;
    if (n < 3) return 0;
    const double e2 = f * (2 - f), e = std::sqrt(e2);
    auto q = [&](double sinp) {
        if (e < 1e-12) return 2 * sinp;
        return (1 - e2) * (sinp / (1 - e2 * sinp * sinp) - 1 / (2 * e) * std::log((1 - e * sinp) / (1 + e * sinp)));
    };
    const double qp = q(1.0);
    const double R2 = a * a * qp / 2;
    double sum = 0;
    for (size_t i = 0; i < n; ++i) {
        const size_t j = (i + 1) % n;
        const double b1 = std::asin(std::clamp(q(std::sin(ll[2 * i] * kRad)) / qp, -1.0, 1.0));
        const double b2 = std::asin(std::clamp(q(std::sin(ll[2 * j] * kRad)) / qp, -1.0, 1.0));
        double dl = (ll[2 * j + 1] - ll[2 * i + 1]) * kRad;
        while (dl > kPi) dl -= 2 * kPi;
        while (dl < -kPi) dl += 2 * kPi;
        const double t1 = std::tan(b1 / 2), t2 = std::tan(b2 / 2);
        sum += 2 * std::atan2(std::tan(dl / 2) * (t1 + t2), 1 + t1 * t2);
    }
    double excess = std::fabs(sum);
    if (excess > 2 * kPi) excess = 4 * kPi - excess;
    return excess * R2;
}

double lengthUnitMetres(const std::string& u) {
    if (u == "M") return 1;
    if (u == "KM") return 1000;
    if (u == "FT") return 0.3048;
    if (u == "USFT") return 1200.0 / 3937;
    if (u == "MI") return 1609.344;
    if (u == "NM") return 1852;
    return 0;
}

double areaUnitSquareMetres(const std::string& u) {
    if (u == "SQM") return 1;
    if (u == "SQKM") return 1e6;
    if (u == "HA") return 1e4;
    if (u == "A") return 4046.8564224;
    if (u == "SQFT") return 0.09290304;
    if (u == "SQMI") return 2589988.110336;
    return 0;
}

}  // namespace leyenda
