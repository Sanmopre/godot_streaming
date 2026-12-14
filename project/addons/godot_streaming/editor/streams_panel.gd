@tool
extends VBoxContainer
## Streams panel: encoders (probed on demand: opening hardware encoders takes a moment) and running streams.

var _encoders: Label
var _streams: Label
var _timer := 0.0


func _ready() -> void:
	custom_minimum_size = Vector2(0, 160)
	var bar := HBoxContainer.new()
	add_child(bar)
	var probe := Button.new()
	probe.text = "Probe encoders"
	probe.pressed.connect(_probe)
	bar.add_child(probe)
	var version := Label.new()
	version.text = "FFmpeg %s" % Engine.get_singleton("Streamer").get_ffmpeg_version()
	bar.add_child(version)
	_encoders = Label.new()
	_encoders.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	_encoders.text = "Encoders: press Probe"
	add_child(_encoders)
	_streams = Label.new()
	_streams.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	add_child(_streams)


func _probe() -> void:
	var names := PackedStringArray()
	for e in Engine.get_singleton("Streamer").get_available_encoders():
		names.append("%s%s" % [e.name, " (hw)" if e.hardware else ""])
	_encoders.text = "Encoders: " + ", ".join(names)


func _process(delta: float) -> void:
	_timer -= delta
	if _timer > 0.0 or not is_visible_in_tree():
		return
	_timer = 0.5
	var lines := PackedStringArray()
	for s in Engine.get_singleton("Streamer").get_streams():
		var st: Dictionary = s.get_stats()
		lines.append("%s  %s %dx%d  %.0f fps  %.0f kbps  dropped %d  %s" % [s.get_url(), st.encoder_name, st.width, st.height,
				st.get("fps_encoded", 0.0), st.get("bitrate_kbps_actual", 0.0), st.get("dropped_frames", 0),
				"connected" if st.get("connected", false) else "waiting"])
	_streams.text = "Streams in the editor: none" if lines.is_empty() else "\n".join(lines)
