// Prints the SDK version, exercises one exported symbol from each library, and
// prints the projection of the raster file named on the command line.
#include <hydrocouplesdk/core/dimension.h>
#include <hydrocouplesdk/spatial/raster.h>
#include <hydrocouplesdk/tools/sigmagrid.h>
#include <hydrocouplesdk/version.h>

#include <cstdio>
#include <string>

int main(int argc, char **argv)
{
    HydroCouple::SDK::Dimension dimension("time");
    const auto interfaces = HydroCouple::SDK::Tools::SigmaLayering::uniform(4);
    std::printf("%s %s %zu\n", HYDROCOUPLESDK_VERSION, dimension.id().c_str(), interfaces.size());

    HydroCouple::SDK::Spatial::Raster raster;
    std::string message;
    if (argc < 2 || !raster.open(argv[1], message)) {
        std::fprintf(stderr, "%s\n", message.c_str());
        return 1;
    }
    std::printf("%s\n", raster.projectionRef().c_str());
    return dimension.id() == "time" && interfaces.size() == 5 ? 0 : 1;
}
