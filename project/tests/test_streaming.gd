extends SceneTree
## godot_streaming tests, run in Godot (a window: capture needs a RenderingDevice, or OpenGL for the fallback):
##   godot --path project -s res://tests/test_streaming.gd [--rendering-driver vulkan|d3d12|opengl3] [-- quick]
## Headless runs (--headless) check the API, the encoders, reading back and the errors, without capture.
## Prints "== all passed" or the failures; exit code 0 / 1.

var failures := 0
var checks := 0
var quick := false
var software := false # a CPU rasteriser (llvmpipe / lavapipe, SwiftShader): speed checks only report
var gpu := false
var headless := false
var tmp := ""


func _initialize() -> void:
	run.call_deferred()


func check(cond: bool, what: String) -> void:
	checks += 1
	if cond:
		print("  ok   ", what)
	else:
		failures += 1
		print("  FAIL ", what)


# A speed check: fails on a GPU, only reported on a software renderer (CI), where it measures the CPU rasteriser.
func check_speed(cond: bool, what: String) -> void:
	if software and not cond:
		print("  info ", what, " (software renderer: not checked)")
		return
	check(cond, what)


func frames(n: int) -> void:
	for i in n:
		await process_frame


func seconds(t: float) -> void:
	var end := Time.get_ticks_msec() + int(t * 1000.0)
	while Time.get_ticks_msec() < end:
		await process_frame


func run() -> void:
	quick = "quick" in OS.get_cmdline_user_args()
	headless = DisplayServer.get_name() == "headless"
	gpu = RenderingServer.get_rendering_device() != null
	var adapter := RenderingServer.get_video_adapter_name().to_lower()
	software = ["llvmpipe", "lavapipe", "softpipe", "swiftshader"].any(func(n: String) -> bool: return n in adapter)
	tmp = OS.get_user_data_dir().path_join("stream_tests")
	DirAccess.make_dir_recursive_absolute(tmp)
	print("godot_streaming tests: %s, %s, FFmpeg %s" % [RenderingServer.get_video_adapter_name(),
			"GPU capture" if gpu else ("headless" if headless else "CPU capture (no RenderingDevice)"),
			Streamer.get_ffmpeg_version()])
	Engine.max_fps = 60
	await test_api()
	await test_errors()
	if not headless:
		var scene := build_scene()
		await frames(10)
		await test_viewport(scene)
		await test_window()
		await test_camera(scene)
		await test_texture()
		await test_network_udp()
		await test_network_srt()
		await test_runtime(scene)
		await test_many(scene)
		await test_cycles(scene)
		await test_cost(scene)
	Streamer.stop_all()
	await frames(5)
	print("%s: %d checks, %d failed" % ["== all passed" if failures == 0 else "== FAILED", checks, failures])
	quit(0 if failures == 0 else 1)


# ------------------------------------------------------------------------------------------------ scene

## A SubViewport showing four colour quadrants (orientation and colour check) plus a 3D world for cameras.
func build_scene() -> Dictionary:
	var vp := SubViewport.new()
	vp.size = Vector2i(640, 360)
	vp.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(vp)
	var colours := [Color(1, 0, 0), Color(0, 0, 1), Color(0, 1, 0), Color(1, 1, 1)] # TL, TR, BL, BR
	for i in 4:
		var r := ColorRect.new()
		r.color = colours[i]
		r.position = Vector2((i % 2) * 320, (i / 2) * 180)
		r.size = Vector2(320, 180)
		vp.add_child(r)
	# The window: the same quadrants (main window source)
	for i in 4:
		var r := ColorRect.new()
		r.color = colours[i]
		r.anchor_left = (i % 2) * 0.5
		r.anchor_right = r.anchor_left + 0.5
		r.anchor_top = (i / 2) * 0.5
		r.anchor_bottom = r.anchor_top + 0.5
		root.add_child(r)
	# 3D: an unshaded yellow box in front of a camera on a magenta background (own world: not drawn in the window)
	var world_vp := SubViewport.new()
	world_vp.size = Vector2i(320, 240)
	world_vp.own_world_3d = true
	world_vp.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(world_vp)
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color(1, 0, 1)
	env.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var we := WorldEnvironment.new()
	we.environment = env
	world_vp.add_child(we)
	var box := MeshInstance3D.new()
	var mesh := BoxMesh.new()
	mesh.size = Vector3(2, 2, 0.1)
	var mat := StandardMaterial3D.new()
	mat.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	mat.albedo_color = Color(1, 1, 0)
	mesh.material = mat
	box.mesh = mesh
	world_vp.add_child(box)
	var cam := Camera3D.new()
	cam.position = Vector3(0, 0, 5)
	cam.fov = 30.0
	world_vp.add_child(cam)
	cam.current = true
	return {"viewport": vp, "camera": cam, "world_viewport": world_vp, "box": box}


func colour_at(info: Dictionary, x: int, y: int) -> Color:
	var img: Image = info.get("image")
	if img == null:
		return Color(-1, -1, -1)
	return img.get_pixel(clampi(x, 0, img.get_width() - 1), clampi(y, 0, img.get_height() - 1))


func near(c: Color, want: Color, tol := 0.06) -> bool:
	return absf(c.r - want.r) <= tol and absf(c.g - want.g) <= tol and absf(c.b - want.b) <= tol


func fmt(c: Color) -> String:
	return "%.2f,%.2f,%.2f" % [c.r, c.g, c.b]


## The 32-bit frame counter the shader burns into the top-left row (16 px squares).
func read_counter(img: Image) -> int:
	var n := 0
	for bit in 32:
		var c := img.get_pixel(bit * 16 + 8, 8)
		n = (n << 1) | (1 if c.r > 0.5 else 0)
	return n


func settings(url: String, size := Vector2i.ZERO, fps := 30) -> StreamSettings:
	var s := StreamSettings.new()
	s.url = url
	s.size = size
	s.fps = fps
	return s


func run_for(out: StreamOutput, t: float) -> void:
	var end := Time.get_ticks_msec() + int(t * 1000.0)
	while Time.get_ticks_msec() < end and out.is_running():
		await process_frame


# ------------------------------------------------------------------------------------------------ tests

func test_api() -> void:
	print("API")
	check(Engine.has_singleton("Streamer"), "Streamer singleton registered by the extension")
	check(ClassDB.class_exists("StreamSettings") and ClassDB.class_exists("StreamOutput") and ClassDB.class_exists("StreamSource"),
			"StreamSettings, StreamOutput, StreamSource classes")
	var t0 := Time.get_ticks_msec()
	var encoders: Array = Streamer.get_available_encoders()
	var names := PackedStringArray()
	for e in encoders:
		names.append("%s%s" % [e.name, "(hw)" if e.hardware else ""])
	check(not encoders.is_empty(), "encoders (probed in %d ms): %s" % [Time.get_ticks_msec() - t0, " ".join(names)])
	check(Streamer.is_codec_supported(StreamSettings.CODEC_MJPEG), "MJPEG always available")
	check(not Streamer.get_default_encoder(StreamSettings.CODEC_AUTO).is_empty(), "default encoder: %s" % Streamer.get_default_encoder(StreamSettings.CODEC_AUTO))
	var protocols: PackedStringArray = Streamer.get_protocols()
	check("file" in protocols and "udp" in protocols and "tcp" in protocols, "protocols: file, udp, tcp%s" % (", srt" if "srt" in protocols else " (no srt)"))
	var s := StreamSettings.new()
	check(s.codec == StreamSettings.CODEC_AUTO and s.quality_mode == StreamSettings.QUALITY_FAST_GOOD and s.fps == 30 and s.b_frames == 0,
			"defaults: auto codec, FAST_GOOD, 30 fps, no B-frames")


func test_errors() -> void:
	print("errors")
	var src := SubViewport.new()
	src.size = Vector2i(64, 64)
	root.add_child(src)
	var errors := []
	var out: StreamOutput = Streamer.create_stream(src, settings(tmp.path_join("x.mkv")))
	out.error.connect(func(m): errors.append(m))
	out.get_settings().encoder_name = "no_such_encoder"
	check(out.start() != OK and not out.is_running() and errors.size() == 1, "unknown encoder: start() fails, error signal (%s)" % [errors[0] if errors else ""])
	errors.clear()
	out = Streamer.create_stream(src, settings(tmp.path_join("y.mkv")))
	out.error.connect(func(m): errors.append(m))
	out.get_settings().extra_options = {"no_such_option": "1"}
	check(out.start() != OK and errors.size() == 1, "unknown encoder option refused (%s)" % [errors[0] if errors else ""])
	errors.clear()
	out = Streamer.create_stream(src, settings("Z:/no/such/dir/z.mkv" if OS.get_name() == "Windows" else "/proc/no/such/z.mkv"))
	out.error.connect(func(m): errors.append(m))
	var started := out.start() == OK
	await seconds(1.0)
	check(started and not out.is_running() and errors.size() == 1, "unwritable file: error signal, stream stops (%s)" % [errors[0] if errors else ""])
	var bad := Streamer.inspect("Z:/nothing.mkv", 10, 1.0)
	check(not str(bad.error).is_empty(), "inspect of a missing file: error")
	src.queue_free()


func test_viewport(scene: Dictionary) -> void:
	print("SubViewport source -> mkv")
	var path := tmp.path_join("viewport.mkv")
	DirAccess.remove_absolute(path)
	var st := settings(path, Vector2i.ZERO, 30)
	st.burn_in_frame_counter = true
	st.gop_seconds = 1.0
	var out: StreamOutput = Streamer.create_stream(scene.viewport, st)
	out.frame_metadata_provider = func(frame_id: int): return "{\"frame\":%d}" % frame_id
	var got := {"started": false, "connected": false, "stopped": false}
	out.started.connect(func(): got.started = true)
	out.client_connected.connect(func(_u): got.connected = true)
	out.stopped.connect(func(): got.stopped = true)
	check(out.start() == OK, "starts (%s, %s)" % [out.get_encoder_name(), out.get_output_size()])
	await run_for(out, 2.0)
	var stats := out.get_stats()
	out.stop()
	check(got.started and got.connected and got.stopped, "signals: started, client_connected (file open), stopped")
	check(stats.fps_captured >= 27 and stats.fps_captured <= 31, "captures at 30 fps (%d)" % stats.fps_captured)
	check(stats.dropped_frames <= 2, "no drops (%d)" % stats.dropped_frames)
	check(stats.gpu_capture == gpu, "GPU capture: %s" % stats.gpu_capture)
	var info := Streamer.inspect(path, 1000, 10.0, 20)
	check(str(info.error).is_empty() and info.width == 640 and info.height == 360, "reads back 640x360 %s (%s)" % [info.codec, info.error])
	check(info.frames >= 54 and info.frames <= 62, "%d frames for 2 s at 30 fps" % info.frames)
	check(absf(info.fps - 30.0) < 2.0, "timestamps at %.1f fps" % info.fps)
	# Quadrants: top left red, top right blue, bottom left green, bottom right white (orientation + colours)
	var tl := colour_at(info, 160, 90); var tr := colour_at(info, 480, 90)
	var bl := colour_at(info, 160, 270); var br := colour_at(info, 480, 270)
	check(near(tl, Color.RED) and near(tr, Color.BLUE) and near(bl, Color.GREEN) and near(br, Color.WHITE),
			"colours and orientation (%s | %s | %s | %s)" % [fmt(tl), fmt(tr), fmt(bl), fmt(br)])
	check(info.color_range == "tv", "limited range BT.709 (%s %s)" % [info.pix_fmt, info.color_range])
	if gpu:
		# Burned-in counter: consecutive decoded frames carry consecutive capture numbers (no duplicates, no gaps)
		var ok := true
		var prev := -1
		var counts := []
		for i in [5, 6, 7, 30, 31]:
			var f := Streamer.inspect(path, i + 1, 5.0, i)
			var n := read_counter(f.image)
			counts.append(n)
			if prev >= 0 and (i == 6 or i == 7 or i == 31) and n != prev + 1:
				ok = false
			prev = n
		check(ok, "frame counter burned in: consecutive frames carry consecutive numbers %s" % [counts])
	if stats.metadata_supported:
		check(info.metadata.size() >= 50 and info.metadata[0].get_string_from_utf8().begins_with("{\"frame\""),
				"SEI metadata from frame_metadata_provider (%d, first %s)" % [info.metadata.size(), info.metadata[0].get_string_from_utf8() if info.metadata else ""])
	else:
		print("       (%s writes no SEI metadata)" % stats.encoder_name)


func test_window() -> void:
	print("window source -> ts (HEVC if available)")
	var path := tmp.path_join("window.ts")
	DirAccess.remove_absolute(path)
	var st := settings(path, Vector2i(640, 360), 30)
	if Streamer.is_codec_supported(StreamSettings.CODEC_HEVC):
		st.codec = StreamSettings.CODEC_HEVC
	var out: StreamOutput = Streamer.create_stream(root, st)
	# A KLV packet per frame, of every length
	var packet := func(frame_id: int) -> PackedByteArray:
		var bytes := PackedByteArray([frame_id])
		bytes.resize(100 + frame_id * 3)
		return bytes
	out.frame_klv_provider = packet
	check(out.start() == OK, "starts (%s, window %s -> %s)" % [out.get_encoder_name(), root.size, out.get_output_size()])
	await run_for(out, 1.5)
	out.stop()
	var info := Streamer.inspect(path, 1000, 10.0, 10)
	check(str(info.error).is_empty() and info.frames >= 38, "%d frames, %s %dx%d" % [info.frames, info.codec, info.width, info.height])
	var same: bool = info.klv_stream and info.klv.size() == info.frames
	for i in info.klv.size():
		same = same and info.klv[i] == packet.call(info.klv[i][0]) and info.klv_frames[i] == i
	check(same, "KLV from frame_klv_provider: a packet per frame, each with its frame's time (%d)" % info.klv.size())
	var tl := colour_at(info, 100, 60); var br := colour_at(info, 540, 300)
	check(near(tl, Color.RED, 0.08) and near(br, Color.WHITE, 0.08), "window scaled to 640x360: red top left, white bottom right (%s, %s)" % [fmt(tl), fmt(br)])


func test_camera(scene: Dictionary) -> void:
	print("Camera3D source (own SubViewport) -> mkv, 15 fps")
	var path := tmp.path_join("camera.mkv")
	DirAccess.remove_absolute(path)
	var st := settings(path, Vector2i(320, 240), 15)
	var out: StreamOutput = Streamer.create_stream(scene.camera, st)
	check(out.start() == OK, "starts (%s)" % out.get_encoder_name())
	await frames(3)
	var vp: SubViewport = out.get_source_viewport()
	check(vp != null and vp.size == Vector2i(320, 240), "the stream's own SubViewport (%s)" % [vp.size if vp else "none"])
	# The camera moves: the mirror follows (the box leaves the centre)
	await run_for(out, 1.0)
	scene.camera.position.x = 3.0
	await run_for(out, 1.0)
	var stats := out.get_stats()
	out.stop()
	scene.camera.position.x = 0.0
	check(vp == null or not is_instance_valid(vp) or vp.is_queued_for_deletion(), "its SubViewport is freed on stop")
	check(stats.fps_captured >= 13 and stats.fps_captured <= 16, "captures at 15 fps (%d)" % stats.fps_captured)
	var first := Streamer.inspect(path, 1000, 10.0, 5)
	var last := Streamer.inspect(path, 1000, 10.0, -1)
	check(first.frames >= 26 and first.frames <= 33, "%d frames for 2 s at 15 fps" % first.frames)
	var c0 := colour_at(first, 160, 120); var c1 := colour_at(last, 160, 120); var corner := colour_at(first, 10, 10)
	check(near(c0, Color(1, 1, 0), 0.1) and near(corner, Color(1, 0, 1), 0.1), "renders the camera's world: yellow box on magenta (%s, %s)" % [fmt(c0), fmt(corner)])
	check(near(c1, Color(1, 0, 1), 0.1), "follows the camera: box out of the centre after it moved (%s)" % fmt(c1))


func test_texture() -> void:
	print("Texture2D source")
	var img := Image.create(256, 128, false, Image.FORMAT_RGBA8)
	img.fill(Color(0.2, 0.6, 0.9))
	var tex := ImageTexture.create_from_image(img)
	var path := tmp.path_join("texture.mkv")
	DirAccess.remove_absolute(path)
	var out: StreamOutput = Streamer.create_stream(tex, settings(path, Vector2i.ZERO, 30))
	check(out.start() == OK, "starts")
	await run_for(out, 1.0)
	out.stop()
	var info := Streamer.inspect(path, 1000, 10.0, 5)
	var c := colour_at(info, 128, 64)
	check(info.width == 256 and info.height == 128 and near(c, Color(0.2, 0.6, 0.9)), "256x128 of the texture's colour (%s)" % fmt(c))


func receive(url: String, n: int, timeout: float) -> Thread:
	var t := Thread.new()
	t.start(func(): return Streamer.inspect(url, n, timeout))
	return t


func test_network_udp() -> void:
	print("UDP (MPEG-TS) loopback")
	var t := receive("udp://127.0.0.1:47101", 40, 10.0)
	await seconds(0.3)
	var out: StreamOutput = Streamer.create_stream(root, settings("udp://127.0.0.1:47101", Vector2i(640, 360), 30))
	check(out.start() == OK, "starts")
	while t.is_alive():
		await process_frame
	var info: Dictionary = t.wait_to_finish()
	var stats := out.get_stats()
	out.stop()
	check(str(info.error).is_empty() and info.frames >= 40, "receiver decoded %d frames %s %dx%d (%s)" % [info.frames, info.codec, info.width, info.height, info.error])
	check(near(colour_at(info, 100, 60), Color.RED, 0.08), "received picture (%s)" % fmt(colour_at(info, 100, 60)))
	check(stats.bitrate_kbps_actual > 0 and stats.bytes_sent > 0, "stats: %.0f kbps, %d bytes" % [stats.bitrate_kbps_actual, stats.bytes_sent])


func test_network_srt() -> void:
	if not "srt" in Streamer.get_protocols():
		print("(no SRT in this FFmpeg build)")
		return
	print("SRT listener: waits for a client, reconnects")
	var events := []
	var st := settings("srt://127.0.0.1:47102?mode=listener", Vector2i(640, 360), 30)
	st.quality_mode = StreamSettings.QUALITY_ULTRA_LOW_LATENCY
	var out: StreamOutput = Streamer.create_stream(root, st)
	out.client_connected.connect(func(_u): events.append("connected"))
	out.client_disconnected.connect(func(_u): events.append("disconnected"))
	check(out.start() == OK, "starts (listening)")
	await seconds(0.5)
	check(events.is_empty() and not out.get_stats().connected, "no client yet: nothing encoded (%d frames)" % out.get_stats().get("frames_encoded", 0))
	var t := receive("srt://127.0.0.1:47102?mode=caller", 30, 10.0)
	while t.is_alive():
		await process_frame
	var info: Dictionary = t.wait_to_finish()
	check(str(info.error).is_empty() and info.frames >= 30, "client decoded %d frames (%s)" % [info.frames, info.error])
	await seconds(1.0)
	check(events.size() >= 2 and events[0] == "connected" and "disconnected" in events, "client_connected, then client_disconnected %s" % [events])
	# A second client: the listener takes it, starting with a keyframe
	t = receive("srt://127.0.0.1:47102?mode=caller", 10, 10.0)
	while t.is_alive():
		await process_frame
	info = t.wait_to_finish()
	check(info.frames >= 10 and events.count("connected") >= 2, "second client served (%d frames, %s)" % [info.frames, events])
	out.stop()


func test_runtime(scene: Dictionary) -> void:
	print("runtime controls")
	var path := tmp.path_join("runtime.ts")
	DirAccess.remove_absolute(path)
	var st := settings(path, Vector2i(640, 360), 30)
	st.gop_seconds = 30.0
	var out: StreamOutput = Streamer.create_stream(scene.viewport, st)
	check(out.start() == OK, "starts")
	await run_for(out, 0.5)
	out.request_keyframe()
	check(out.set_bitrate(800), "set_bitrate(800)")
	await run_for(out, 0.5)
	out.pause()
	var before: int = out.get_stats().frames_encoded
	await seconds(0.5)
	var during: int = out.get_stats().frames_encoded - before
	out.resume()
	await run_for(out, 0.5)
	var stats := out.get_stats()
	out.stop()
	check(out.is_paused() == false and during <= 2, "pause: capture stops (%d frames while paused)" % during)
	check(stats.bitrate_kbps_target == 800, "target bitrate %d kbps" % stats.bitrate_kbps_target)
	var info := Streamer.inspect(path, 1000, 10.0)
	check(info.keyframes >= 3, "keyframes: first, requested, after resume, in a 30 s GOP (%d)" % info.keyframes)
	for key in ["fps_captured", "fps_encoded", "dropped_frames", "encode_ms_avg", "bitrate_kbps_actual", "queue_depth", "encoder_name", "uptime_s"]:
		if not stats.has(key):
			check(false, "stats has %s" % key)
	check(true, "stats: %s" % JSON.stringify(stats).left(200))


func test_many(scene: Dictionary) -> void:
	print("several streams at once (independent sizes, fps, codecs)")
	var specs := [
		[scene.viewport, Vector2i(640, 360), 30, StreamSettings.CODEC_AUTO, "many_a.mkv"],
		[root, Vector2i(1280, 720), 60, StreamSettings.CODEC_AUTO, "many_b.ts"],
		[scene.camera, Vector2i(320, 240), 10, StreamSettings.CODEC_MJPEG, "many_c.mkv"],
	]
	var outs := []
	for sp in specs:
		var st := settings(tmp.path_join(sp[4]), sp[1], sp[2])
		st.codec = sp[3]
		var out: StreamOutput = Streamer.create_stream(sp[0], st)
		check(out.start() == OK, "%s starts (%s %s @ %d)" % [sp[4], out.get_encoder_name(), sp[1], sp[2]])
		outs.append(out)
	check(Streamer.get_streams().size() == 3, "Streamer.get_streams(): 3")
	await seconds(2.0)
	for out in outs:
		out.stop()
	for i in specs.size():
		var info := Streamer.inspect(tmp.path_join(specs[i][4]), 1000, 10.0)
		var want: int = specs[i][2] * 2
		check(info.width == specs[i][1].x and info.frames <= want * 1.1,
				"%s: %dx%d, at most %d frames (%d)" % [specs[i][4], info.width, info.height, int(want * 1.1), info.frames])
		check_speed(info.frames >= want * 0.85, "%s: %d frames (~%d)" % [specs[i][4], info.frames, want])


func test_cycles(scene: Dictionary) -> void:
	print("start/stop cycles (leaks)")
	var n := 10 if quick else 40
	var objects_before := 0
	for round in 2:
		for i in n:
			var out: StreamOutput = Streamer.create_stream(scene.viewport if i % 2 == 0 else scene.camera,
					settings(tmp.path_join("cycle.ts"), Vector2i(320, 180), 30))
			out.start()
			await frames(3)
			out.stop()
		await frames(10)
		if round == 0:
			objects_before = Performance.get_monitor(Performance.OBJECT_COUNT)
	var objects_after: int = Performance.get_monitor(Performance.OBJECT_COUNT)
	check(objects_after - objects_before <= 8, "%d start/stop cycles: objects %d -> %d" % [n, objects_before, objects_after])
	check(Streamer.get_streams().is_empty(), "no streams left")


func test_cost(scene: Dictionary) -> void:
	if not gpu:
		return
	print("frame cost: 1280x720 window, uncapped (vsync off), with and without a 720p60 stream")
	Engine.max_fps = 0
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	await seconds(0.5)
	var base := await frame_stats(2.0)
	var out: StreamOutput = Streamer.create_stream(root, settings(tmp.path_join("cost.ts"), Vector2i(1280, 720), 60))
	out.start()
	await seconds(0.5)
	var with := await frame_stats(3.0)
	var stats := out.get_stats()
	out.stop()
	Engine.max_fps = 60
	print("       without: %.3f ms/frame (max %.1f) | with: %.3f ms/frame (max %.1f) | encode %.2f ms on its thread (%s), %d dropped" % [
			base.avg, base.max, with.avg, with.max, stats.encode_ms_avg, stats.encoder_name, stats.dropped_frames])
	# Extra time per second, shared by the 60 captures of that second
	var per_capture: float = (with.avg - base.avg) * (1000.0 / with.avg) / 60.0
	check_speed(per_capture < 1.5, "a 720p60 stream costs %.2f ms of main/render time per captured frame (GPU conversion + readback copy)" % per_capture)
	check(with.max < 50.0, "no stall: longest frame %.1f ms" % with.max)
	check_speed(stats.fps_encoded >= 55, "encodes at 60 fps (%.0f)" % stats.fps_encoded)


func frame_stats(t: float) -> Dictionary:
	var count := 0
	var mx := 0.0
	var start := Time.get_ticks_usec()
	var last := start
	var end := start + int(t * 1e6)
	while last < end:
		await process_frame
		var now := Time.get_ticks_usec()
		mx = maxf(mx, (now - last) / 1000.0)
		last = now
		count += 1
	return {"avg": (last - start) / 1000.0 / maxf(count, 1), "max": mx}
