// The ABI/loader test never creates a platform or makes a network request.
#include "win.hpp"
std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop&,std::function<void(const std::string&)>) { return {}; }
