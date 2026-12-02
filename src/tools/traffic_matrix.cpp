#include "osrm/road_traffic.hpp"
#include "util/program_options_path.hpp"

#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>

int main(int argc, char **argv)
{
    namespace po = boost::program_options;
    try
    {
        std::filesystem::path graph, traffic, locations;
        std::vector<std::filesystem::path> calendar, output;
        unsigned threads;
        std::int64_t departure;
        po::options_description options("osrm-traffic-matrix options");
        options.add_options()("help,h", "Show options")(
            "graph", po::value(&graph)->required(), "Contracted driving graph base path")(
            "traffic", po::value(&traffic)->required(), "Prepared weekly RTW1 road index")(
            "calendar",
            po::value(&calendar)->composing()->required(),
            "Local service-day RTC1 calendar")("locations",
                                               po::value(&locations)->required(),
                                               "Text file, longitude latitude per line")(
            "output", po::value(&output)->composing(), "Destination FTM1 file")(
            "depart-at",
            po::value(&departure),
            "Return A-to-B duration at the supplied Unix timestamp (two locations)")(
            "threads,t",
            po::value(&threads)->default_value(std::max(1u, std::thread::hardware_concurrency())),
            "Maximum parallel origins");
        po::variables_map args;
        po::store(po::parse_command_line(argc, argv, options), args);
        if (args.count("help"))
        {
            std::cout << options << '\n';
            return 0;
        }
        po::notify(args);
        std::ifstream input(locations);
        if (!input)
            throw std::runtime_error("Cannot open locations");
        std::vector<osrm::util::Coordinate> points;
        std::string line;
        while (std::getline(input, line))
        {
            double lon, lat;
            std::string extra;
            std::istringstream parts(line);
            if (!(parts >> lon >> lat) || (parts >> extra) || !std::isfinite(lon) ||
                std::abs(lon) > 180 || !std::isfinite(lat) || std::abs(lat) > 90)
                throw std::runtime_error("Expected longitude latitude on each line");
            points.emplace_back(osrm::FloatLongitude(lon), osrm::FloatLatitude(lat));
        }
        if (input.bad())
            throw std::runtime_error("Cannot read locations");
        const auto start = std::chrono::steady_clock::now();
        auto seconds = [](auto since)
        { return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count(); };
        if (args.count("depart-at"))
        {
            if (points.size() != 2 || calendar.size() != 1 || !output.empty())
                throw std::runtime_error("--depart-at requires two locations and one calendar");
            osrm::RoadTrafficPlan plan(graph, traffic, points, threads);
            auto duration = plan.durationAt(0, 1, calendar.front(), departure);
            if (duration)
                std::cout << "{\"duration\":" << std::setprecision(15) << *duration << "}\n";
            else
                std::cout << "{\"duration\":null}\n";
            return 0;
        }
        if (calendar.size() != output.size())
            throw std::runtime_error("Supply one --output per --calendar");
        if (calendar.size() == 1)
        {
            osrm::buildRoadTrafficMatrix(
                graph, traffic, calendar.front(), points, output.front(), threads);
        }
        else
        {
            osrm::RoadTrafficPlan plan(graph, traffic, points, threads);
            std::cout << "prepare_seconds=" << seconds(start) << '\n';
            for (std::size_t i = 0; i < calendar.size(); ++i)
            {
                const auto before = std::chrono::steady_clock::now();
                plan.writeMatrix(calendar[i], output[i], threads);
                std::cout << "day=" << i << " evaluate_seconds=" << seconds(before) << '\n';
            }
        }
        std::cout << "locations=" << points.size() << " seconds=" << seconds(start) << '\n';
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
