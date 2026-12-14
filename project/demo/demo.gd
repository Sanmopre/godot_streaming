extends Node3D
## godot_streaming demo: three cameras orbit a small scene; each has a stream (codec from the encoders that work
## here, URL, start / stop, live stats). Watch with, e.g.:
##   ffplay -fflags nobuffer -flags low_delay -framedrop "srt://127.0.0.1:9001"
##   ffplay -fflags nobuffer -flags low_delay udp://127.0.0.1:9102
## The defaults: camera 1 SRT listener on 9001, camera 2 UDP to 127.0.0.1:9102, camera 3 records to user://.

const DEFAULT_URLS := ["srt://0.0.0.0:9001?mode=listener", "udp://127.0.0.1:9102", "user://camera3.mkv"]

var _cameras: Array[Camera3D] = []
var _rows: Array[Dictionary] = []
var _t := 0.0


func _ready() -> void:
	_build_world()
	if not Engine.has_singleton("Streamer"):
		var l := Label.new()
		l.text = "godot_streaming is not loaded"
		add_child(l)
		return
	_build_ui()


func _build_world() -> void:
	var env := Environment.new()
	env.background_mode = Environment.BG_SKY
	env.sky = Sky.new()
	env.sky.sky_material = ProceduralSkyMaterial.new()
	env.tonemap_mode = Environment.TONE_MAPPER_FILMIC
	var we := WorldEnvironment.new()
	we.environment = env
	add_child(we)
	var sun := DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-50, 30, 0)
	sun.shadow_enabled = true
	add_child(sun)
	var ground := MeshInstance3D.new()
	ground.mesh = PlaneMesh.new()
	ground.mesh.size = Vector2(40, 40)
	add_child(ground)
	for i in 12:
		var m := MeshInstance3D.new()
		m.mesh = [BoxMesh.new(), SphereMesh.new(), CylinderMesh.new()][i % 3]
		var mat := StandardMaterial3D.new()
		mat.albedo_color = Color.from_hsv(i / 12.0, 0.7, 0.9)
		m.material_override = mat
		var a := TAU * i / 12.0
		m.position = Vector3(cos(a) * 6.0, 0.5 + (i % 3) * 0.5, sin(a) * 6.0)
		add_child(m)
	for i in 3:
		var c := Camera3D.new()
		c.fov = [70.0, 40.0, 20.0][i]
		add_child(c)
		_cameras.append(c)
	var main := Camera3D.new()
	main.position = Vector3(0, 14, 18)
	add_child(main)
	main.look_at(Vector3.ZERO)
	main.current = true


func _build_ui() -> void:
	var panel := PanelContainer.new()
	panel.position = Vector2(8, 8)
	add_child(panel)
	var box := VBoxContainer.new()
	panel.add_child(box)
	var head := Label.new()
	head.text = "godot_streaming  FFmpeg %s  (%s capture)" % [Streamer.get_ffmpeg_version().get_slice("-", 0),
			"GPU" if Streamer.is_gpu_capture() else "CPU"]
	box.add_child(head)
	var encoders: Array = Streamer.get_available_encoders()
	for i in 3:
		var row := HBoxContainer.new()
		box.add_child(row)
		var name_label := Label.new()
		name_label.text = "Camera %d" % (i + 1)
		row.add_child(name_label)
		var codec := OptionButton.new()
		codec.add_item("auto")
		for e in encoders:
			codec.add_item("%s%s" % [e.name, " (hw)" if e.hardware else ""])
			codec.set_item_metadata(codec.item_count - 1, e.name)
		row.add_child(codec)
		var url := LineEdit.new()
		url.text = DEFAULT_URLS[i]
		url.custom_minimum_size.x = 320
		row.add_child(url)
		var button := Button.new()
		button.text = "Start"
		row.add_child(button)
		var stats := Label.new()
		stats.custom_minimum_size.x = 420
		row.add_child(stats)
		var r := {"codec": codec, "url": url, "button": button, "stats": stats, "out": null}
		button.pressed.connect(_toggle.bind(i))
		_rows.append(r)


func _toggle(i: int) -> void:
	var r: Dictionary = _rows[i]
	if r.out != null and r.out.is_running():
		r.out.stop()
		return
	var st := StreamSettings.new()
	st.url = r.url.text
	st.size = Vector2i(1280, 720)
	st.fps = 30
	var item: int = r.codec.selected
	if item > 0:
		st.encoder_name = r.codec.get_item_metadata(item)
	var out: StreamOutput = Streamer.create_stream(_cameras[i], st)
	# Bound methods, not lambdas capturing `r`: `r` holds the stream (a reference cycle)
	out.error.connect(_on_error.bind(i))
	out.stopped.connect(_on_stopped.bind(i))
	if out.start() == OK:
		r.button.text = "Stop"
	r.out = out


func _on_error(message: String, i: int) -> void:
	_rows[i].stats.text = "error: " + message


func _on_stopped(i: int) -> void:
	_rows[i].button.text = "Start"


func _exit_tree() -> void:
	for r in _rows:
		r.out = null


func _process(delta: float) -> void:
	_t += delta
	for i in _cameras.size():
		var a := _t * (0.3 + i * 0.15) + i * 2.0
		var radius := 12.0 - i * 2.0
		_cameras[i].position = Vector3(cos(a) * radius, 3.0 + i, sin(a) * radius)
		_cameras[i].look_at(Vector3(0, 1, 0))
	for r in _rows:
		if r.out != null and r.out.is_running():
			var s: Dictionary = r.out.get_stats()
			r.stats.text = "%s  %.0f fps  %.0f kbps  %.1f ms  dropped %d  %s" % [s.encoder_name, s.get("fps_encoded", 0.0),
					s.get("bitrate_kbps_actual", 0.0), s.get("encode_ms_avg", 0.0), s.get("dropped_frames", 0),
					"connected" if s.get("connected", false) else "waiting for a client"]
