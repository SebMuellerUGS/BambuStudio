#include "../../src/slic3r/GUI/BambuConnectImport.hpp"
#include <cassert>
#include <fstream>
#include <random>

int main()
{
    namespace fs = std::filesystem;
    using namespace Slic3r::GUI::ConnectImport;
    assert(component("C:\\A B&x#%+?.3mf") == "C%3A%5CA%20B%26x%23%25%2B%3F.3mf");
    assert(component("\xc3\xbc") == "%C3%BC");
    assert(import_url(fs::path("plate.gcode.3mf"), "A&B") ==
           "bambu-connect://import-file?path=plate.gcode.3mf&name=A%26B&version=1.0.0");
    const auto dir = fs::temp_directory_path() / ("connect-test-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir)) return 1;
    const auto file = dir / "plate.gcode.3mf";
    {
        auto package = std::make_shared<Package>(file);
        std::ofstream(file) << "test";
        auto pending = package;
        package.reset();
        assert(fs::exists(file));
    }
    assert(!fs::exists(dir));
    return 0;
}
