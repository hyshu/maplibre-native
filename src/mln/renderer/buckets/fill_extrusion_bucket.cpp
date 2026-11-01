#include <mln/renderer/buckets/fill_extrusion_bucket.hpp>

#include <mln/map/transform_state.hpp>
#include <mln/renderer/bucket_parameters.hpp>
#include <mln/renderer/layers/render_fill_extrusion_layer.hpp>
#include <mln/renderer/render_static_data.hpp>
#include <mln/style/layers/fill_extrusion_layer_impl.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/math.hpp>

#include <variant>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif

#include <mapbox/earcut.hpp>

#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <cassert>
#include <cstring>

namespace mapbox {
namespace util {
template <>
struct nth<0, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.x; };
};

template <>
struct nth<1, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.y; };
};

template <>
struct nth<0, mln::GeometryCoordinateFloat> {
    static float get(const mln::GeometryCoordinateFloat& t) { return t.x; };
};

template <>
struct nth<1, mln::GeometryCoordinateFloat> {
    static float get(const mln::GeometryCoordinateFloat& t) { return t.y; };
};
} // namespace util
} // namespace mapbox

namespace mln {

using namespace style;

struct GeometryTooLongException : std::exception {};

namespace {

template <typename T>
uint64_t bitsOf(T value) {
    static_assert(sizeof(T) == sizeof(uint64_t));
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

} // namespace

FillExtrusionBucket::FillExtrusionBucket(
    const FillExtrusionBucket::PossiblyEvaluatedLayoutProperties& layout_,
    const std::map<std::string, Immutable<style::LayerProperties>>& layerPaintProperties,
    const float zoom,
    const uint32_t /* overscaling */)
    : layout(std::move(layout_)) {
    for (const auto& pair : layerPaintProperties) {
        paintPropertyBinders.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(pair.first),
            std::forward_as_tuple(getEvaluated<FillExtrusionLayerProperties>(pair.second), zoom));
    }
}

FillExtrusionBucket::~FillExtrusionBucket() {
    sharedVertices->release();
}

void FillExtrusionBucket::addFeature(const GeometryTileFeature& feature,
                                     const GeometryCollection& geometry,
                                     const ImagePositions& patternPositions,
                                     const PatternLayerMap& patternDependencies,
                                     std::size_t index,
                                     const CanonicalTileID& canonical) {
    double roundedCornerDistance = layout.get<FillExtrusionRoundedCornerDistance>();

    const auto vertexOffset = vertices.elements();

    FillExtrusionFeaturePart part;
    part.featureIndex = static_cast<uint32_t>(index);
    feature.getID().match(
        [&](uint64_t value) {
            part.idType = FillExtrusionFeatureIdType::Unsigned;
            part.idValue = value;
        },
        [&](int64_t value) {
            part.idType = FillExtrusionFeatureIdType::Signed;
            part.idValue = bitsOf(value);
        },
        [&](double value) {
            part.idType = FillExtrusionFeatureIdType::Double;
            part.idValue = bitsOf(value);
        },
        [&](const std::string& value) {
            const auto& text = featureIdStrings.emplace_back(value);
            part.idType = FillExtrusionFeatureIdType::String;
            part.idLength = static_cast<uint32_t>(text.size());
            part.idValue = reinterpret_cast<uintptr_t>(text.data());
        },
        [](const auto&) {});

    uint32_t nextPolygonIndex = 0;
    for (auto& polygon : classifyRings(geometry)) {
        // Number every classified polygon so indices match query results.
        part.polygonIndex = nextPolygonIndex++;

        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::variant<GeometryCollection, GeometryCollectionFloat> polyVariant = polygon;
        if (roundedCornerDistance > 0) {
            polyVariant = roundPolygonCorners(polygon, roundedCornerDistance);
        }

        std::size_t totalVertices = 0;

        std::visit(
            [&totalVertices](const auto& poly) {
                for (const auto& ring : poly) {
                    totalVertices += ring.size();
                    if (totalVertices > std::numeric_limits<uint16_t>::max()) throw GeometryTooLongException();
                }
            },
            polyVariant);

        if (totalVertices == 0) continue;

        std::vector<uint32_t> flatIndices;
        flatIndices.reserve(totalVertices);

        std::size_t startVertices = vertices.elements();
        const std::size_t startIndices = triangles.elements();

        if (triangleSegments.empty() || triangleSegments.back().vertexLength + (5 * (totalVertices - 1) + 1) >
                                            std::numeric_limits<uint16_t>::max()) {
            triangleSegments.emplace_back(startVertices, triangles.elements());
            featurePartSegmentStarts.push_back(featureParts.size());
        }

        auto& triangleSegment = triangleSegments.back();
        assert(triangleSegment.vertexLength <= std::numeric_limits<uint16_t>::max());
        auto triangleIndex = static_cast<uint16_t>(triangleSegment.vertexLength);

        assert(triangleIndex + (5 * (totalVertices - 1) + 1) <= std::numeric_limits<uint16_t>::max());

        const auto processRingPoints =
            [&](const Point<double>& p1, const std::optional<Point<double>>& p2, std::size_t& edgeDistance) {
#if MLN_USE_FILL_EXTRUSION_INSTANCING
                vertices.emplace_back(layoutVertex(p1, edgeDistance, !p2));
                flatIndices.emplace_back(triangleIndex);
                triangleIndex++;

                if (p2) {
                    const size_t dist = util::dist<uint16_t>(p1, *p2);
                    if (edgeDistance + dist > static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
                        edgeDistance = 0;
                    }

                    edgeDistance += dist;
                }
#else
                vertices.emplace_back(FillExtrusionBucket::layoutVertex(p1, 0, 0, 1, edgeDistance));
                flatIndices.emplace_back(triangleIndex);
                triangleIndex++;

                if (p2) {
                    const Point<double> perp = util::unit(util::perp(*p2 - p1));

                    const size_t dist = util::dist<uint16_t>(p1, *p2);
                    if (edgeDistance + dist > static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
                        edgeDistance = 0;
                    }

                    vertices.emplace_back(FillExtrusionBucket::layoutVertex(*p2, perp.x, perp.y, 0, edgeDistance));
                    vertices.emplace_back(FillExtrusionBucket::layoutVertex(*p2, perp.x, perp.y, 1, edgeDistance));

                    edgeDistance += dist;

                    vertices.emplace_back(FillExtrusionBucket::layoutVertex(p1, perp.x, perp.y, 0, edgeDistance));
                    vertices.emplace_back(FillExtrusionBucket::layoutVertex(p1, perp.x, perp.y, 1, edgeDistance));

                    // ┌──────┐
                    // │ 0  1 │ Counter-Clockwise winding order.
                    // │      │ Triangle 1: 0 => 2 => 1
                    // │ 2  3 │ Triangle 2: 1 => 2 => 3
                    // └──────┘
                    triangles.emplace_back(triangleIndex, triangleIndex + 2, triangleIndex + 1);
                    triangles.emplace_back(triangleIndex + 1, triangleIndex + 2, triangleIndex + 3);
                    triangleIndex += 4;
                    triangleSegment.vertexLength += 4;
                    triangleSegment.indexLength += 6;
                }
#endif
            };

        std::vector<uint32_t> indices;
        std::visit(
            [&indices, processRingPoints](const auto& poly) {
                for (const auto& ring : poly) {
                    std::size_t nVertices = ring.size();

                    if (nVertices == 0) continue;

                    std::size_t edgeDistance = 0;

                    for (std::size_t i = 0; i < nVertices; i++) {
                        const auto p1 = convertPoint<double>(ring[i]);

                        std::optional<Point<double>> p2 = std::nullopt;
                        if (i < nVertices - 1) {
                            p2 = convertPoint<double>(ring[i + 1]);
                        }
                        processRingPoints(p1, p2, edgeDistance);
                    }
                }

                indices = mapbox::earcut(poly);
            },
            polyVariant);

        std::size_t nIndices = indices.size();
        assert(nIndices % 3 == 0);

        for (std::size_t i = 0; i < nIndices; i += 3) {
            // Counter-Clockwise winding order.
            triangles.emplace_back(static_cast<uint16_t>(flatIndices[indices[i]]),
                                   static_cast<uint16_t>(flatIndices[indices[i + 2]]),
                                   static_cast<uint16_t>(flatIndices[indices[i + 1]]));
        }

        triangleSegment.vertexLength += totalVertices;
        triangleSegment.indexLength += nIndices;

        part.vertexOffset = static_cast<uint32_t>(startVertices - triangleSegment.vertexOffset);
        part.vertexCount = static_cast<uint32_t>(vertices.elements() - startVertices);
        part.indexOffset = static_cast<uint32_t>(startIndices - triangleSegment.indexOffset);
        part.indexCount = static_cast<uint32_t>(triangles.elements() - startIndices);
        featureParts.push_back(part);

        if (instanceSegments.empty()) {
            instanceSegments.emplace_back(RenderStaticData::fillExtrusionSegment());
        }
        instanceSegments.back().instanceCount += totalVertices;
    }

    for (auto& pair : paintPropertyBinders) {
        const auto it = patternDependencies.find(pair.first);
        if (it != patternDependencies.end()) {
            pair.second.populateVertexVectors(
                feature, vertices.elements(), index, patternPositions, it->second, canonical);
        } else {
            pair.second.populateVertexVectors(feature, vertices.elements(), index, patternPositions, {}, canonical);
        }
    }

    if (retainFeaturesById) {
        const auto vertexCount = vertices.elements() - vertexOffset;
        if (vertexCount > 0) {
            retainFeature(feature, vertexOffset, vertexCount);
        }
    }
}

void FillExtrusionBucket::upload([[maybe_unused]] gfx::UploadPass& uploadPass) {
    uploaded = true;
    // Layout is final: once these are in GPU buffers the CPU copies are dropped, unless the map
    // reads them back to report rendered features.
    if (retainFeaturesById) {
        return;
    }
    sharedVertices->release();
    sharedTriangles->release();
    for (auto& pair : paintPropertyBinders) {
        pair.second.release();
    }
}

std::span<const FillExtrusionFeaturePart> FillExtrusionBucket::featurePartsForSegment(std::size_t segment) const {
    if (segment >= featurePartSegmentStarts.size()) return {};
    const std::size_t begin = featurePartSegmentStarts[segment];
    const std::size_t end = segment + 1 < featurePartSegmentStarts.size() ? featurePartSegmentStarts[segment + 1]
                                                                         : featureParts.size();
    return std::span<const FillExtrusionFeaturePart>(featureParts).subspan(begin, end - begin);
}

bool FillExtrusionBucket::hasData() const {
    return !triangleSegments.empty();
}

float FillExtrusionBucket::getQueryRadius(const RenderLayer& layer) const {
    const auto& evaluated = getEvaluated<FillExtrusionLayerProperties>(layer.evaluatedProperties);
    const std::array<float, 2>& translate = evaluated.get<FillExtrusionTranslate>();
    return util::length(translate[0], translate[1]);
}

void FillExtrusionBucket::update(const FeatureStates& states,
                                 const GeometryTileLayer& layer,
                                 const std::string& layerID,
                                 const ImagePositions& imagePositions) {
    auto it = paintPropertyBinders.find(layerID);
    if (it != paintPropertyBinders.end()) {
        it->second.updateVertexVectors(states, layer, imagePositions);
        uploaded = false;

        sharedVertices->updateModified();
    }
}

std::array<float, 3> FillExtrusionBucket::lightColor(const EvaluatedLight& light) {
    const auto color = light.get<LightColor>();
    return {{color.r, color.g, color.b}};
}

std::array<float, 3> FillExtrusionBucket::lightPosition(const EvaluatedLight& light, const TransformState& state) {
    auto lightPos = light.get<LightPosition>().getCartesian();
    mat3 lightMat;
    matrix::identity(lightMat);
    if (light.get<LightAnchor>() == LightAnchorType::Viewport) {
        matrix::rotate(lightMat, lightMat, -state.getBearing());
    }
    matrix::transformMat3f(lightPos, lightPos, lightMat);
    return lightPos;
}

float FillExtrusionBucket::lightIntensity(const EvaluatedLight& light) {
    return light.get<LightIntensity>();
}

} // namespace mln
