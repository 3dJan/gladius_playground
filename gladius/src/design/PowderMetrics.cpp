#include "PowderMetrics.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>

namespace gladius::design
{
    namespace
    {
        struct SliceGeom
        {
            double dx = 1.0;
            double dy = 1.0;
            double dz = 1.0;
        };

        [[nodiscard]] SliceGeom sliceGeometry(slicer::SdfGrid const & grid,
                                              std::vector<float> const & sliceHeightsMm,
                                              std::size_t si) noexcept
        {
            SliceGeom geom;
            geom.dx = std::max(std::abs(static_cast<double>(grid.cellSizeX())), 1e-6);
            geom.dy = std::max(std::abs(static_cast<double>(grid.cellSizeY())), 1e-6);
            if (si + 1u < sliceHeightsMm.size())
            {
                geom.dz = std::abs(static_cast<double>(sliceHeightsMm[si + 1u] - sliceHeightsMm[si]));
            }
            else if (si > 0u)
            {
                geom.dz = std::abs(static_cast<double>(sliceHeightsMm[si] - sliceHeightsMm[si - 1u]));
            }
            return geom;
        }
    } // namespace

    PowderBedMetrics computePowderBedMetrics(std::vector<slicer::SdfGrid> const & slices,
                                             std::vector<float> const & sliceHeightsMm)
    {
        PowderBedMetrics metrics;
        if (slices.empty() || slices.size() != sliceHeightsMm.size())
        {
            return metrics;
        }

        // Uniform grids are required for slice-to-slice void connectivity.
        auto const & reference = slices.front();
        if (reference.width < 3 || reference.height < 3)
        {
            return metrics;
        }
        std::size_t const planeSize = static_cast<std::size_t>(reference.width) * reference.height;
        for (auto const & grid : slices)
        {
            if (grid.width != reference.width || grid.height != reference.height
                || grid.values.size() != planeSize)
            {
                return metrics;
            }
        }

        int const width = reference.width;
        int const height = reference.height;
        std::size_t const totalCells = planeSize * slices.size();

        auto isVoid = [&](std::size_t si, int x, int y) -> bool {
            return slices[si].values[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)] > 0.0f;
        };

        // 0 = material, 1 = void unreachable so far, 2 = exterior-connected void.
        std::vector<uint8_t> state(totalCells, 0u);
        std::deque<std::size_t> frontier;
        for (std::size_t si = 0; si < slices.size(); ++si)
        {
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    if (isVoid(si, x, y))
                    {
                        state[si * planeSize + static_cast<std::size_t>(y) * width + x] = 1u;
                    }
                }
            }
        }

        // Seed the flood fill from every border void cell: powder arrives from outside the model.
        for (std::size_t si = 0; si < slices.size(); ++si)
        {
            auto seedIfBorder = [&](int x, int y)
            {
                if (isVoid(si, x, y))
                {
                    std::size_t const idx = si * planeSize + static_cast<std::size_t>(y) * width + x;
                    if (state[idx] == 1u)
                    {
                        state[idx] = 2u;
                        frontier.push_back(idx);
                    }
                }
            };
            for (int x = 0; x < width; ++x)
            {
                seedIfBorder(x, 0);
                seedIfBorder(x, height - 1);
            }
            for (int y = 0; y < height; ++y)
            {
                seedIfBorder(0, y);
                seedIfBorder(width - 1, y);
            }
        }

        auto decode = [&](std::size_t idx, std::size_t & si, int & x, int & y) noexcept
        {
            si = idx / planeSize;
            std::size_t const inPlane = idx % planeSize;
            x = static_cast<int>(inPlane % static_cast<std::size_t>(width));
            y = static_cast<int>(inPlane / static_cast<std::size_t>(width));
        };

        auto expand = [&](std::size_t si, int x, int y)
        {
            std::size_t const idx = si * planeSize + static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x);
            if (state[idx] != 1u || !isVoid(si, x, y))
            {
                return;
            }
            state[idx] = 2u;
            frontier.push_back(idx);
        };

        while (!frontier.empty())
        {
            std::size_t const idx = frontier.front();
            frontier.pop_front();
            std::size_t si = 0;
            int x = 0;
            int y = 0;
            decode(idx, si, x, y);

            if (x > 0)
            {
                expand(si, x - 1, y);
            }
            if (x + 1 < width)
            {
                expand(si, x + 1, y);
            }
            if (y > 0)
            {
                expand(si, x, y - 1);
            }
            if (y + 1 < height)
            {
                expand(si, x, y + 1);
            }
            if (si > 0u)
            {
                expand(si - 1u, x, y);
            }
            if (si + 1u < slices.size())
            {
                expand(si + 1u, x, y);
            }
        }

        // Anything void but unreached is trapped powder. While counting cavities, track the
        // narrowest exterior-connected throat that touches them: that is the evacuation opening.
        double trappedVolume = 0.0;
        double minOpeningAreaMm2 = std::numeric_limits<double>::max();
        bool anyCavity = false;

        for (std::size_t si = 0; si < slices.size(); ++si)
        {
            SliceGeom const geom = sliceGeometry(slices[si], sliceHeightsMm, si);
            double const cellArea = geom.dx * geom.dy;
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    std::size_t const idx = si * planeSize + static_cast<std::size_t>(y) * width + x;
                    if (state[idx] != 1u)
                    {
                        continue;
                    }
                    anyCavity = true;
                    trappedVolume += cellArea * geom.dz;

                    auto touchingExterior = [&](int nx, int ny)
                    {
                        if (nx < 0 || nx >= width || ny < 0 || ny >= height)
                        {
                            return;
                        }
                        std::size_t const nIdx =
                          si * planeSize + static_cast<std::size_t>(ny) * width + static_cast<std::size_t>(nx);
                        if (state[nIdx] == 2u)
                        {
                            // A single grid cell of exterior void facing the cavity forms an
                            // opening whose cross-section is approximately one cell wide.
                            minOpeningAreaMm2 = std::min(minOpeningAreaMm2, std::min(geom.dx, geom.dy) * geom.dz);
                        }
                    };
                    touchingExterior(x - 1, y);
                    touchingExterior(x + 1, y);
                    touchingExterior(x, y - 1);
                    touchingExterior(x, y + 1);
                    if (si > 0u)
                    {
                        std::size_t const nIdx = (si - 1u) * planeSize + static_cast<std::size_t>(y) * width + x;
                        if (state[nIdx] == 2u)
                        {
                            minOpeningAreaMm2 = std::min(minOpeningAreaMm2, cellArea);
                        }
                    }
                    if (si + 1u < slices.size())
                    {
                        std::size_t const nIdx = (si + 1u) * planeSize + static_cast<std::size_t>(y) * width + x;
                        if (state[nIdx] == 2u)
                        {
                            minOpeningAreaMm2 = std::min(minOpeningAreaMm2, cellArea);
                        }
                    }
                }
            }
        }

        metrics.trappedCavityVolumeMm3 = trappedVolume;
        metrics.hasClosedCavities = anyCavity;
        // A cavity without any exterior-facing cell is fully sealed: zero opening area.
        metrics.minEvacuationOpeningAreaMm2 =
          anyCavity && minOpeningAreaMm2 < std::numeric_limits<double>::max() ? minOpeningAreaMm2 : 0.0;
        return metrics;
    }
} // namespace gladius::design
