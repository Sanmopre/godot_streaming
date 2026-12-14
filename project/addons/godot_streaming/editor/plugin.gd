@tool
extends EditorPlugin
## godot_streaming's editor side: a "Streams" bottom panel listing the encoders that work on this machine and the
## streams running in the editor process (tool scripts), with their stats. The game's streams run in the game.

const StreamsPanel := preload("res://addons/godot_streaming/editor/streams_panel.gd")

var _panel: Control


func _enter_tree() -> void:
	if not Engine.has_singleton("Streamer"):
		push_warning("godot_streaming: the extension is not loaded (missing library for this platform?)")
		return
	_panel = StreamsPanel.new()
	_panel.name = "Streams"
	add_control_to_bottom_panel(_panel, "Streams")


func _exit_tree() -> void:
	if _panel != null:
		remove_control_from_bottom_panel(_panel)
		_panel.queue_free()
		_panel = null
