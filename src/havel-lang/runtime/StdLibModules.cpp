#include "havel-lang/compiler/runtime/HostBridge.hpp"
#include "havel-lang/compiler/vm/VMApi.hpp"
#include "dl/Loader.hpp"
#include "c/ModulePlugin.h"

namespace havel {

void registerStdLibWithVM(compiler::HostBridge &bridge) {
 compiler::VMApi api(*bridge.context().vm);
 auto &loader = bridge.extensionLoader();
 auto &vm = *bridge.context().vm;

 loader.addModulePaths();

 auto available = loader.scanModules();

 for (auto &mod : available) {
 if (mod.eager) {
 auto plugin = loader.loadModulePlugin(mod.name);
 if (plugin) {
 // The scope tells the VM that the objects the plugin publishes are that
 // module's namespace: an unknown member on them raises instead of
 // resolving to null.
 compiler::VM::HostModuleScope scope(vm, mod.name);
 plugin->register_fn(static_cast<void *>(&api));
 }
 } else {
 std::string modName = mod.name;
 vm.registerLazyModule(modName, [&loader, modName](compiler::VMApi &a) {
 auto plugin = loader.loadModulePlugin(modName);
 if (plugin) {
 compiler::VM::HostModuleScope scope(a.vm(), modName);
 plugin->register_fn(static_cast<void *>(&a));
 }
 }, mod.aliases);
 }
 }

}

}
