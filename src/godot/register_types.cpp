#include "stream_source.h"
#include "streamer.h"

#include <gdextension_interface.h>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/defs.hpp>
#include <godot_cpp/godot.hpp>

using namespace godot;

static Streamer *g_streamer = nullptr;

static void initialize(ModuleInitializationLevel level) {
	if (level != MODULE_INITIALIZATION_LEVEL_SCENE)
		return;
	GDREGISTER_CLASS(StreamSettings);
	GDREGISTER_CLASS(StreamOutput);
	GDREGISTER_CLASS(Streamer);
	GDREGISTER_INTERNAL_CLASS(StreamerHelper);
	GDREGISTER_CLASS(StreamSource);
	// The singleton registers itself: no autoload, nothing written to project.godot
	g_streamer = memnew(Streamer);
	Engine::get_singleton()->register_singleton("Streamer", g_streamer);
}

static void uninitialize(ModuleInitializationLevel level) {
	if (level != MODULE_INITIALIZATION_LEVEL_SCENE)
		return;
	if (g_streamer != nullptr) {
		Engine::get_singleton()->unregister_singleton("Streamer");
		memdelete(g_streamer);
		g_streamer = nullptr;
	}
}

extern "C" {
GDExtensionBool GDE_EXPORT godot_streaming_init(GDExtensionInterfaceGetProcAddress get_proc_address, GDExtensionClassLibraryPtr library,
		GDExtensionInitialization *init) {
	GDExtensionBinding::InitObject init_obj(get_proc_address, library, init);
	init_obj.register_initializer(initialize);
	init_obj.register_terminator(uninitialize);
	init_obj.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);
	return init_obj.init();
}
}
