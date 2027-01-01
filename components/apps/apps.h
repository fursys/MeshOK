#pragma once

#include "sdkconfig.h"

// Conditional includes based on Kconfig settings
#ifdef CONFIG_APP_ENABLE_CALCULATOR
#include "calculator/Calculator.hpp"
#endif

#ifdef CONFIG_APP_ENABLE_SETTINGS
#include "setting/Setting.hpp"
#endif

#ifdef CONFIG_APP_ENABLE_MESHCORE
#include "meshcore/MeshCoreApp.hpp"
#endif