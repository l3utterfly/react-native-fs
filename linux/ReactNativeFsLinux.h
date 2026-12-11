#pragma once

#include <ReactCommon/CallInvoker.h>
#include <ReactCommon/TurboModule.h>

#include <memory>

namespace rnfs {

/** The name JavaScript looks the module up by, on every platform. */
inline constexpr const char *kModuleName = "ReactNativeFs";

/** ReactNativeFs for Linux. The host creates one per React instance. */
std::shared_ptr<facebook::react::TurboModule> makeReactNativeFsModule(
    const std::shared_ptr<facebook::react::CallInvoker> &jsInvoker);

} // namespace rnfs
