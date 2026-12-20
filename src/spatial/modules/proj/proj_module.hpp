#pragma once
#include "spatial/compat/compat_function.hpp"

namespace spatial {

class ExtensionLoader;

bool IdentifyProjCRS(const char *crs, string &auth_name, string &auth_code);
void RegisterProjModule(ExtensionLoader &db);

} // namespace spatial
