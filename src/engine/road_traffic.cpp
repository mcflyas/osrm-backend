#include "osrm/road_traffic.hpp"

#include "storage/storage_config.hpp"
#include "engine/algorithm.hpp"
#include "engine/api/route_api.hpp"
#include "engine/area_route.hpp"
#include "engine/datafacade_provider.hpp"
#include "engine/plugins/plugin_base.hpp"
#include "engine/routing_algorithms.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace osrm
{
namespace
{
using engine::api::RouteParameters;
using Algorithm = engine::routing_algorithms::ch::Algorithm;
constexpr unsigned Interval = 300;
constexpr unsigned Quarter = 900;
constexpr unsigned Week = 7 * 96;

struct Calendar
{
    std::int64_t start;
    unsigned samples;
    std::vector<std::uint16_t> slots;
};

class BinaryInput
{
  public:
    explicit BinaryInput(const std::filesystem::path &path) : stream(path, std::ios::binary)
    {
        stream.exceptions(std::ios::failbit | std::ios::badbit);
        remaining = std::filesystem::file_size(path);
    }
    void bytes(void *data, std::size_t length)
    {
        if (length > remaining)
            throw std::runtime_error("Truncated traffic file");
        stream.read(static_cast<char *>(data), length);
        remaining -= length;
    }
    template <class T> T read()
    {
        T result;
        bytes(&result, sizeof(result));
        return result;
    }
    void magic(std::string_view expected)
    {
        std::array<char, 4> actual;
        bytes(actual.data(), actual.size());
        if (expected != std::string_view(actual.data(), actual.size()))
            throw std::runtime_error("Unsupported traffic file format");
    }
    std::uintmax_t remaining;

  private:
    std::ifstream stream;
};

Calendar readCalendar(const std::filesystem::path &path)
{
    BinaryInput input(path);
    input.magic("RTC1");
    Calendar day;
    day.start = input.read<std::int64_t>();
    day.samples = input.read<std::uint32_t>();
    auto size = input.read<std::uint32_t>();
    if (day.samples < 2 || day.samples > 2 * 86400 / Interval + 1 || day.start < -(1LL << 50) ||
        day.start > (1LL << 50) || size <= (day.samples - 1) * Interval / Quarter ||
        size > 10 * 96 || input.remaining != size * sizeof(std::uint16_t))
        throw std::runtime_error("Invalid service-day calendar");
    day.slots.resize(size);
    input.bytes(day.slots.data(), input.remaining);
    if (std::any_of(day.slots.begin(), day.slots.end(), [](auto slot) { return slot >= Week; }))
        throw std::runtime_error("Invalid weekly traffic slot");
    return day;
}

struct Arc
{
    unsigned profile;
    double fraction;
    double length;
};

class RoadIndex
{
  public:
    RoadIndex(const std::filesystem::path &path, const engine::datafacade::BaseDataFacade &facade)
    {
        BinaryInput input(path);
        input.magic("RTW1");
        auto size = input.read<std::uint32_t>();
        auto count = input.read<std::uint32_t>();
        auto checksum = input.read<std::uint32_t>();
        auto entries = input.read<std::uint64_t>();
        if (!size || size > 4096 || !count || checksum != facade.GetCheckSum())
            throw std::runtime_error("Traffic index and driving graph must match (index checksum " +
                                     std::to_string(checksum) + ", graph checksum " +
                                     std::to_string(facade.GetCheckSum()) + ")");
        std::string version(size, '\0');
        input.bytes(version.data(), size);
        if (version != facade.GetTimestamp())
            throw std::runtime_error("Traffic index data_version differs from graph");
        if (std::uint64_t(count) * sizeof(Profile) > input.remaining ||
            entries != (input.remaining - std::uint64_t(count) * sizeof(Profile)) / 28 ||
            (input.remaining - std::uint64_t(count) * sizeof(Profile)) % 28)
            throw std::runtime_error("Invalid weekly traffic index length");
        profiles.resize(count);
        input.bytes(profiles.data(), profiles.size() * sizeof(Profile));
        for (auto &p : profiles)
            for (auto &v : p)
                v = std::max(v, 0);
        struct DirectedArc
        {
            unsigned from, to;
            Arc arc;
        };
        std::vector<DirectedArc> directed;
        directed.reserve(entries);
        for (std::uint64_t i = 0; i < entries; ++i)
        {
            auto from = input.read<std::uint32_t>();
            auto to = input.read<std::uint32_t>();
            Arc arc{input.read<std::uint32_t>(), input.read<double>(), input.read<double>()};
            if (!arc.profile || arc.profile >= count || !std::isfinite(arc.fraction) ||
                arc.fraction < 0 || arc.fraction > 1 || !std::isfinite(arc.length) ||
                arc.length <= 0)
                throw std::runtime_error("Invalid traffic arc");
            directed.push_back({from, to, arc});
        }
        std::sort(directed.begin(),
                  directed.end(),
                  [](const auto &a, const auto &b)
                  { return std::tie(a.from, a.to) < std::tie(b.from, b.to); });
        if (!directed.empty())
        {
            if (directed.back().from >= facade.GetNumberOfCoordinates())
                throw std::runtime_error("Traffic node outside driving graph");
            offsets.resize(std::size_t(directed.back().from) + 2);
        }
        targets.reserve(entries);
        arcs.reserve(entries);
        for (const auto &edge : directed)
        {
            if (edge.to >= facade.GetNumberOfCoordinates() ||
                (offsets[edge.from + 1] && targets.back() == edge.to))
                throw std::runtime_error("Invalid directed traffic node pair");
            ++offsets[edge.from + 1];
            targets.push_back(edge.to);
            arcs.push_back(edge.arc);
        }
        std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    }
    using Profile = std::array<std::int32_t, Week>;
    std::vector<Profile> profiles;
    const Arc *find(unsigned from, unsigned to) const
    {
        if (std::size_t(from) + 1 >= offsets.size())
            return nullptr;
        for (auto pos = offsets[from]; pos < offsets[from + 1]; ++pos)
            if (targets[pos] == to)
                return &arcs[pos];
        return nullptr;
    }

  private:
    std::vector<std::size_t> offsets;
    std::vector<unsigned> targets;
    std::vector<Arc> arcs;
};

// A node describes a section with one observed road profile. Routes from the
// same origin often share entire initial sequences. Evaluate those clocks once.
struct Section
{
    int parent;
    unsigned profile;
    double seconds;
    double fraction;
    bool operator==(const Section &) const = default;
};
struct Node
{
    Section section;
    int first_child = -1, sibling = -1, destination = -1;
};

struct OriginRow
{
    const RoadIndex &index;
    std::vector<Node> tree{{Section{-1, 0, 0, 0}}};
    std::vector<std::uint32_t> distances;
    std::vector<int> next_destination;
    std::vector<int> leaf;
    std::vector<double> base_duration;
    int parent = 0, depth = 0, max_depth = 0;
    unsigned owner = 0;
    double fraction = 0, seconds = 0;

    OriginRow(std::size_t count, const RoadIndex &traffic)
        : index(traffic), distances(count), next_destination(count, -1), leaf(count, 0),
          base_duration(count)
    {
    }
    void start()
    {
        parent = 0;
        depth = 0;
        seconds = 0;
        fraction = 0;
        owner = 0;
    }
    void flush()
    {
        if (!(fraction || seconds))
            return;
        Section s{parent, owner, seconds, fraction};
        int child = tree[parent].first_child;
        while (child != -1 && !(tree[child].section == s))
            child = tree[child].sibling;
        if (child == -1)
        {
            child = static_cast<int>(tree.size());
            const auto sibling = tree[parent].first_child;
            tree[parent].first_child = child;
            tree.push_back({s, -1, sibling, -1});
        }
        parent = child;
        max_depth = std::max(max_depth, ++depth);
        seconds = 0;
        fraction = 0;
    }
    void append(unsigned id, double duration, double share)
    {
        if (id != owner)
        {
            flush();
            owner = id;
        }
        seconds += duration;
        fraction += share;
    }
    void finish(int dest, double base, double metres)
    {
        flush();
        distances[dest] = std::lround(metres);
        base_duration[dest] = base;
        leaf[dest] = parent;
        next_destination[dest] = tree[parent].destination;
        tree[parent].destination = dest;
    }
    static int fifoDelay(double arrival, std::int64_t departure, double base, int previous)
    {
        const auto delay = std::max(0, int(std::floor((arrival - departure - base) + 0.5)));
        return std::max(delay, previous - int(Interval));
    }
    static double advance(double time,
                          const Section &section,
                          const RoadIndex::Profile &profile,
                          const Calendar &day)
    {
        const auto quarter = static_cast<std::size_t>((time - day.start) / Quarter);
        if (quarter >= day.slots.size())
            throw std::runtime_error("Route exceeds traffic calendar");
        return time + (section.seconds + profile[day.slots[quarter]] * section.fraction / 1000.);
    }
    std::optional<double>
    durationAt(std::size_t j, const Calendar &day, std::int64_t departure) const
    {
        if (departure < day.start ||
            departure > day.start + std::int64_t(day.samples - 1) * Interval)
            throw std::out_of_range("Departure is outside the service day");
        const auto base = base_duration.at(j);
        if (base < 0)
            return std::nullopt;
        std::vector<int> path;
        for (int i = leaf[j]; i; i = tree[i].section.parent)
            path.push_back(i);
        const auto elapsed = static_cast<unsigned>(departure - day.start);
        const auto slot = elapsed / Interval;
        const auto last = std::min(day.samples - 1, slot + 1);
        int previous = 0, at_departure = 0;
        for (unsigned k = 0; k <= last; ++k)
        {
            const auto start = day.start + k * Interval;
            double time = start;
            for (auto i = path.rbegin(); i != path.rend(); ++i)
            {
                const auto &section = tree[*i].section;
                if (section.profile)
                {
                    time = advance(time, section, index.profiles[section.profile], day);
                }
                else
                    time += section.seconds;
            }
            previous = fifoDelay(time, start, base, previous);
            if (k == slot)
                at_departure = previous;
        }
        return std::lround(base) + at_departure +
               double(elapsed % Interval) / Interval * (previous - at_departure);
    }
    std::vector<std::uint32_t> evaluate(const Calendar &day) const
    {
        const auto n = day.samples;
        const auto width = n + 3;
        std::vector<std::uint32_t> values(distances.size() * width);
        for (std::size_t j = 0; j < distances.size(); ++j)
        {
            values[j * width] = base_duration[j] < 0
                                    ? UINT32_MAX
                                    : static_cast<std::uint32_t>(std::lround(base_duration[j]));
            values[j * width + 1] = distances[j];
        }
        std::vector<double> stack((std::size_t(max_depth) + 1) * n);
        for (unsigned k = 0; k < n; ++k)
            stack[k] = day.start + k * Interval;
        struct Frame
        {
            int node;
            int depth;
        };
        std::vector<Frame> pending{{0, 0}};
        while (!pending.empty())
        {
            const auto [id, level] = pending.back();
            pending.pop_back();
            const auto &node = tree[id];
            auto *out = &stack[std::size_t(level) * n];
            if (level)
            {
                const auto *in = out - n;
                const auto &s = node.section;
                if (s.profile)
                {
                    const auto &p = index.profiles[s.profile];
                    for (unsigned k = 0; k < n; ++k)
                    {
                        out[k] = advance(in[k], s, p, day);
                    }
                }
                else
                    for (unsigned k = 0; k < n; ++k)
                        out[k] = in[k] + s.seconds;
            }
            for (int j = node.destination; j != -1; j = next_destination[j])
            {
                int previous = 0;
                auto *cell = values.data() + std::size_t(j) * width + 3;
                for (unsigned k = 0; k < n; ++k)
                {
                    previous =
                        fifoDelay(out[k], day.start + k * Interval, base_duration[j], previous);
                    cell[k] = previous;
                }
            }
            for (int child = node.first_child; child != -1; child = tree[child].sibling)
                pending.push_back({child, level + 1});
        }
        return values;
    }
};

struct LegBuilder : engine::api::RouteAPI
{
    using RouteAPI::MakeLegs;
    using RouteAPI::RouteAPI;
};
struct Snapper : engine::plugins::BasePlugin
{
    using BasePlugin::GetPhantomNodes;
    using BasePlugin::SnapPhantomNodes;
};
// Match the endpoint distance precision in OSRM's route annotations when prorating a road.
double wireValue(double d)
{
    char chars[48];
    auto r = std::to_chars(chars, chars + 48, d, std::chars_format::general, 10);
    double rounded;
    if (r.ec != std::errc{} || std::from_chars(chars, r.ptr, rounded).ec != std::errc{})
        throw std::runtime_error("invalid decimal");
    return rounded;
}
void addSegment(OriginRow &row, uint32_t from, uint32_t to, double ds, double metres, bool endpoint)
{
    if (endpoint)
        metres = wireValue(metres);
    const auto *matched = metres > 0 ? row.index.find(from, to) : nullptr;
    if (!matched)
    {
        row.append(0, ds, 0);
        return;
    }
    const auto &a = *matched;
    double part = a.fraction * (endpoint ? std::min(1., metres / a.length) : 1.);
    row.append(a.profile, ds, part);
}
void recordLeg(OriginRow &row,
               int j,
               const osrm::engine::guidance::RouteLeg &leg,
               const osrm::engine::guidance::LegGeometry &geo)
{
    row.start();
    size_t cursor = 0;
    double arrival = 0, clock = 0;
    const auto size = geo.annotations.size();
    if (geo.node_ids.size() != size + 1)
        throw std::runtime_error("invalid geometry");
    for (const auto &step : leg.steps)
    {
        double total = std::round(step.duration * 10.) / 10.;
        if (step.maneuver.waypoint_type == osrm::engine::guidance::WaypointType::Arrive)
        {
            arrival += total;
            continue;
        }
        size_t n = step.geometry_end - step.geometry_begin - 1;
        if ((!n && total) || cursor + n > size)
            throw std::runtime_error("invalid step");
        auto end = cursor + n;
        double sum = 0;
        for (size_t k = cursor; k < end; k++)
            sum += geo.annotations[k].duration;
        const double correction = total - sum;
        for (; cursor < end; cursor++)
        {
            auto &a = geo.annotations[cursor];
            double ds = a.duration;
            if (cursor + 1 == end)
                ds += correction;
            addSegment(row,
                       geo.node_ids[cursor],
                       geo.node_ids[cursor + 1],
                       ds,
                       a.distance,
                       cursor == 0 || cursor + 1 == size);
        }
        clock += total;
    }
    if (cursor != size || std::abs(clock + arrival - leg.duration) > 0.11)
        throw std::runtime_error("invalid route clock");
    if (arrival)
    {
        row.flush();
        row.append(0, arrival, 0);
    }
    row.finish(j, leg.duration, std::round(leg.distance * 10.) / 10.);
}
class MatrixOutput
{
  public:
    MatrixOutput(const std::filesystem::path &output, std::uint32_t count, const Calendar &day)
        : destination(output), stride(std::uint64_t(count) * (day.samples + 3) * 4)
    {
        if (count && count > std::numeric_limits<std::int64_t>::max() / stride)
            throw std::runtime_error("Matrix exceeds file size limit");
        // A private sibling directory gives concurrent writers distinct partial files.
        for (unsigned attempt = 0; attempt < 16; ++attempt)
        {
            directory = destination;
            directory += ".partial-" + std::to_string(std::random_device{}());
            if (std::filesystem::create_directory(directory))
                break;
            directory.clear();
        }
        if (directory.empty())
            throw std::runtime_error("Cannot reserve temporary matrix output");
        try
        {
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file.open(directory / "matrix", std::ios::binary | std::ios::out);
            file.write("FTM1", 4);
            file.write(reinterpret_cast<const char *>(&count), 4);
            file.write(reinterpret_cast<const char *>(&day.samples), 4);
            file.write(reinterpret_cast<const char *>(&day.start), 8);
        }
        catch (...)
        {
            cleanup();
            throw;
        }
    }
    ~MatrixOutput() { cleanup(); }
    void row(unsigned i, const std::vector<std::uint32_t> &values)
    {
        std::lock_guard lock(mutex);
        file.seekp(20 + i * stride);
        file.write(reinterpret_cast<const char *>(values.data()), stride);
    }
    void publish()
    {
        file.close();
        const auto path = directory / "matrix";
#ifdef _WIN32
        const int fd = ::_wopen(path.c_str(), _O_RDWR | _O_BINARY);
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "Opening matrix for sync");
        const int synced = ::_commit(fd);
        const int saved_errno = errno;
        ::_close(fd);
#else
        const int fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "Opening matrix for sync");
        const int synced = ::fsync(fd);
        const int saved_errno = errno;
        ::close(fd);
#endif
        if (synced)
            throw std::system_error(saved_errno, std::generic_category(), "Flushing matrix");
        std::filesystem::rename(path, destination);
    }

  private:
    void cleanup() noexcept
    {
        std::error_code ec;
        std::filesystem::remove(directory / "matrix", ec);
        std::filesystem::remove(directory, ec);
    }
    std::filesystem::path destination, directory;
    std::uint64_t stride;
    std::ofstream file;
    std::mutex mutex;
};
template <class Work> void forEachOrigin(std::size_t count, unsigned threads, Work work)
{
    if (!threads)
        throw std::runtime_error("At least one thread is required");
    std::atomic<unsigned> next{};
    std::atomic<bool> failed{};
    std::mutex failure_mutex;
    std::exception_ptr error;
    auto run = [&]
    {
        try
        {
            while (!failed.load(std::memory_order_relaxed))
            {
                const auto i = next.fetch_add(1);
                if (i >= count)
                    break;
                work(i);
            }
        }
        catch (...)
        {
            failed.store(true);
            std::lock_guard lock(failure_mutex);
            if (!error)
                error = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> workers;
        for (unsigned w = 0; w < std::min<std::size_t>(count, threads); ++w)
            workers.emplace_back(run);
    }
    if (error)
        std::rethrow_exception(error);
}

template <class Consumer>
std::shared_ptr<RoadIndex> preparePaths(const std::filesystem::path &graph,
                                        const std::filesystem::path &weekly_index,
                                        const std::vector<util::Coordinate> &locations,
                                        unsigned threads,
                                        Consumer consume)
{
    if constexpr (std::endian::native != std::endian::little)
        throw std::runtime_error("Traffic binary format requires a little-endian host");
    if (locations.empty() || locations.size() > std::numeric_limits<int>::max() || !threads ||
        std::any_of(locations.begin(), locations.end(), [](auto c) { return !c.IsValid(); }))
        throw std::runtime_error("Invalid locations or thread count");
    RouteParameters params;
    params.steps = true;
    params.overview = RouteParameters::OverviewType::False;
    params.annotations = true;
    params.coordinates = locations;
    // Snapping is valid even for a singleton matrix.
    if (params.coordinates.size() == 1)
        params.coordinates.push_back(locations[0]);
    engine::ImmutableProvider<Algorithm> provider{storage::StorageConfig{graph}};
    const auto facade = provider.Get(params);
    if (!facade)
        throw std::runtime_error("Driving facade unavailable");
    auto traffic = std::make_shared<RoadIndex>(weekly_index, *facade);
    const Snapper snapper;
    const auto snaps = snapper.GetPhantomNodes(*facade, params);
    if (snaps.size() != params.coordinates.size())
        throw std::runtime_error("Cannot snap a matrix location");
    forEachOrigin(locations.size(),
                  threads,
                  [&](unsigned i)
                  {
                      engine::SearchEngineData<Algorithm> heaps;
                      heaps.selectDataset(facade);
                      engine::RoutingAlgorithms<Algorithm> search{heaps, facade};
                      LegBuilder legs(*facade, params);

                      OriginRow row(locations.size(), *traffic);
                      for (unsigned j = 0; j < locations.size(); ++j)
                      {
                          if (i == j)
                              continue;
                          auto endpoints = snapper.SnapPhantomNodes({snaps[i], snaps[j]});
                          auto route =
                              search.DirectShortestPathSearch({endpoints[0], endpoints[1]});
                          if (!route.is_valid())
                          {
                              row.base_duration[j] = -1;
                              continue;
                          }
                          std::vector<engine::PhantomNodeCandidates *> waypoints{&endpoints[0],
                                                                                 &endpoints[1]};
                          engine::area::useGeodesicWhereShorter(*facade, route, waypoints);
                          auto [parts, geometries] =
                              legs.MakeLegs(route.leg_endpoints,
                                            route.unpacked_path_segments,
                                            route.source_traversed_in_reverse,
                                            route.target_traversed_in_reverse,
                                            false);
                          recordLeg(row, j, parts.at(0), geometries.at(0));
                      }
                      consume(i, std::move(row));
                  });
    return traffic;
}
} // namespace

void buildRoadTrafficMatrix(const std::filesystem::path &graph,
                            const std::filesystem::path &weekly_index,
                            const std::filesystem::path &calendar,
                            const std::vector<util::Coordinate> &locations,
                            const std::filesystem::path &output,
                            unsigned threads)
{
    if (locations.size() > std::numeric_limits<int>::max())
        throw std::runtime_error("Too many coordinates");
    const auto day = readCalendar(calendar);
    MatrixOutput matrix(output, locations.size(), day);
    preparePaths(graph,
                 weekly_index,
                 locations,
                 threads,
                 [&](unsigned i, OriginRow row) { matrix.row(i, row.evaluate(day)); });
    matrix.publish();
}

struct RoadTrafficPlan::Impl
{
    std::shared_ptr<RoadIndex> traffic;
    std::vector<std::unique_ptr<OriginRow>> rows;
};

RoadTrafficPlan::RoadTrafficPlan(const std::filesystem::path &graph,
                                 const std::filesystem::path &weekly_index,
                                 const std::vector<util::Coordinate> &locations,
                                 unsigned threads)
    : impl(std::make_unique<Impl>())
{
    impl->rows.resize(locations.size());
    impl->traffic = preparePaths(graph,
                                 weekly_index,
                                 locations,
                                 threads,
                                 [&](unsigned i, OriginRow row)
                                 {
                                     // Drop unused vector capacity before keeping paths for
                                     // subsequent service days.
                                     row.tree.shrink_to_fit();
                                     impl->rows[i] = std::make_unique<OriginRow>(std::move(row));
                                 });
}
RoadTrafficPlan::~RoadTrafficPlan() = default;
std::optional<double> RoadTrafficPlan::durationAt(std::size_t from,
                                                  std::size_t to,
                                                  const std::filesystem::path &calendar,
                                                  std::int64_t departure) const
{ return impl->rows.at(from)->durationAt(to, readCalendar(calendar), departure); }
void RoadTrafficPlan::writeMatrix(const std::filesystem::path &calendar,
                                  const std::filesystem::path &output,
                                  unsigned threads) const
{
    const auto day = readCalendar(calendar);
    MatrixOutput matrix(output, impl->rows.size(), day);
    forEachOrigin(impl->rows.size(),
                  threads,
                  [&](unsigned i) { matrix.row(i, impl->rows[i]->evaluate(day)); });
    matrix.publish();
}
} // namespace osrm
