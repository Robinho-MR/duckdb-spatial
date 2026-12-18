#pragma once
#include "spatial/compat/compat_function.hpp"

namespace spatial {

class ExtensionLoader;

void RegisterGDALModule(ExtensionLoader &loader);
void RegisterExtraFunction(ExtensionLoader &loader);
} // namespace spatial
