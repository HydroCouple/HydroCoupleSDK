// Prints the SDK version and exercises one exported symbol from each library.
#include <hydrocouplesdk/core/dimension.h>
#include <hydrocouplesdk/tools/sigmagrid.h>
#include <hydrocouplesdk/version.h>

#include <cstdio>

int main()
{
    HydroCouple::SDK::Dimension dimension("time");
    const auto interfaces = HydroCouple::SDK::Tools::SigmaLayering::uniform(4);
    std::printf("%s %s %zu\n", HYDROCOUPLESDK_VERSION, dimension.id().c_str(), interfaces.size());
    return dimension.id() == "time" && interfaces.size() == 5 ? 0 : 1;
}
