// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Page viewports and their measurement dictionaries (ISO 32000-2 12.9): rectilinear scales and geospatial
// coordinates.
#pragma once
#include <string>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class Document;

struct ScaleUnit {
    std::string label;
    double factor = 0;  // default user space units -> this unit (0: absent)
};

struct GeoMap {
    std::vector<double> lpts;    // unit-square points of the viewport, pairwise
    std::vector<double> gpts;    // latitude, longitude pairs
    std::vector<double> bounds;  // unit-square polygon where the map is valid; empty: all of it
    double affine[6] = {0, 0, 0, 0, 0, 0};  // u, v -> lat, lon when not 4 points
    bool quad = false;                      // 4 points in order: bilinear
    double a = 6378137, f = 1 / 298.257223563;  // ellipsoid (WGS 84 unless the CRS names another)
    std::string crs;                            // WKT, or EPSG:n
    std::string lengthUnit = "M", areaUnit = "SQM";  // preferred display units (/PDU)

    // u, v in the viewport's unit square -> latitude, longitude in degrees
    bool toGeo(double u, double v, double& lat, double& lon) const;
    bool fromGeo(double lat, double lon, double& u, double& v) const;
    bool inBounds(double u, double v) const;
};

struct MeasureViewport {
    double bbox[4] = {0, 0, 0, 0};  // as written: the unit square's axes run from (bbox[0], bbox[1]) to (bbox[2], bbox[3])
    std::string name;
    enum Kind { None, Scale, Geo } kind = None;
    // Scale
    std::string ratio;
    ScaleUnit x, y, distance, area;  // y.factor 0: as x
    double cyx = 1;
    double origin[2] = {0, 0};
    // Geo
    GeoMap geo;

    bool contains(double px, double py) const;
    void unit(double px, double py, double& u, double& v) const;
    void page(double u, double v, double& px, double& py) const;
};

// The page's viewports, in file order.
std::vector<MeasureViewport> readViewports(Document& doc, const Dict* page);
// The last viewport containing the point (12.9.1), or -1.
int viewportAt(const std::vector<MeasureViewport>& vps, double x, double y);

// Geodesic distance in metres on an ellipsoid (semi-major axis a, flattening f).
double geodesicDistance(double lat1, double lon1, double lat2, double lon2, double a, double f);
// Area in square metres of a polygon of latitude, longitude pairs on an ellipsoid.
double geodesicArea(const std::vector<double>& latlon, double a, double f);
// Metres (square metres) per unit of a /PDU unit name; 0 when unknown.
double lengthUnitMetres(const std::string& u);
double areaUnitSquareMetres(const std::string& u);

}  // namespace leyenda
