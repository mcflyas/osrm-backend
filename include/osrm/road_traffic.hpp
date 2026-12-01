#ifndef OSRM_ROAD_TRAFFIC_HPP
#define OSRM_ROAD_TRAFFIC_HPP

#include "osrm/coordinate.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace osrm
{
// One FTM1 row per source, in the order supplied. Durations follow the car CH path.
void buildRoadTrafficMatrix(const std::filesystem::path &graph,
                            const std::filesystem::path &weekly_index,
                            const std::filesystem::path &calendar,
                            const std::vector<util::Coordinate> &locations,
                            const std::filesystem::path &output,
                            unsigned threads);

// Retain the fixed routes when several service days share the same graph, traffic
// revision and ordered stop list. Each call evaluates the requested day's clocks.
class RoadTrafficPlan
{
  public:
    RoadTrafficPlan(const std::filesystem::path &graph,
                    const std::filesystem::path &weekly_index,
                    const std::vector<util::Coordinate> &locations,
                    unsigned threads);
    ~RoadTrafficPlan();
    // The same FIFO curve and interpolation used by the solver. Unreachable pairs return nullopt.
    std::optional<double> durationAt(std::size_t from,
                                     std::size_t to,
                                     const std::filesystem::path &calendar,
                                     std::int64_t departure) const;
    void writeMatrix(const std::filesystem::path &calendar,
                     const std::filesystem::path &output,
                     unsigned threads) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace osrm
#endif
