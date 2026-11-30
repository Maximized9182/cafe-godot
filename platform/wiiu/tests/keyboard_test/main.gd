extends Control

# Cafe Godot system keyboard test (Cafe.show_keyboard). Buttons on any
# controller (or the keys 1-4 on PC): A default, B numpad, X password, Y NNID
# squares. The result shows below; the game gets no input while the keyboard
# is up, so the label's counter of button presses must not move meanwhile.

var cafe: Object
var label: Label
var presses := 0
var result := "(nothing typed yet)"


func _ready() -> void:
	RenderingServer.set_default_clear_color(Color(0.12, 0.13, 0.2))
	label = Label.new()
	label.position = Vector2(60, 60)
	label.add_theme_font_size_override("font_size", 34)
	add_child(label)
	if Engine.has_singleton("Cafe"):
		cafe = Engine.get_singleton("Cafe")
		cafe.keyboard_finished.connect(_finished)
	_update()


func _finished(text: String, accepted: bool) -> void:
	result = "%s: \"%s\" (%d chars)" % ["OK" if accepted else "cancelled", text, text.length()]
	print("[keyboard] ", result)
	_update()


func _update() -> void:
	var vis: bool = cafe != null and cafe.is_keyboard_visible()
	label.text = "Cafe keyboard test\n\nA: default text   B: numpad (max 6)\nX: password (hidden)   Y: NNID, squares, max 16\n\nLast result:\n%s\n\nKeyboard on screen: %s\nButton presses seen by the game: %d\nCafe singleton: %s" % [result, vis, presses, cafe != null]


func _process(_dt: float) -> void:
	_update()


func _open(options: Dictionary) -> void:
	if cafe == null:
		result = "no Cafe singleton"
	elif not cafe.show_keyboard(options):
		result = "show_keyboard returned false"
		print("[keyboard] ", result)


func _input(event: InputEvent) -> void:
	var button := -1
	if event is InputEventJoypadButton and event.pressed:
		button = event.button_index
	elif event is InputEventKey and event.pressed and not event.echo:
		match event.keycode:
			KEY_1: button = JOY_BUTTON_A
			KEY_2: button = JOY_BUTTON_B
			KEY_3: button = JOY_BUTTON_X
			KEY_4: button = JOY_BUTTON_Y
	if button < 0:
		return
	presses += 1
	match button:
		JOY_BUTTON_A:
			_open({"text": "hello", "hint": "Type something", "max_length": 40})
		JOY_BUTTON_B:
			_open({"keyboard_type": cafe.KEYBOARD_NUMPAD if cafe else 1, "max_length": 6, "hint": "PIN"})
		JOY_BUTTON_X:
			_open({"password_mode": 1, "hint": "Password", "max_length": 20})
		JOY_BUTTON_Y:
			_open({"keyboard_type": 3, "input_type": 0, "max_length": 16, "hint": "Name"})
