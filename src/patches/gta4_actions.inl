// The game's player actions (CControl, see patches/gta4_controls.cpp) and their keyboard / mouse
// bindings, in [KeyboardMouse] of config.toml. Included by user/config_def.h (the bindings) and
// gta4_controls.cpp (the table) with their own GTA4_ACTION.
//
// GTA4_ACTION(index, name, kind, default binding)
//   index:   INPUT_* index; the action's ioValue is at CControl + 2328 + 12 * index
//   kind:    Button; AxisNeg / AxisPos for the two halves of an axis (the pad feeds both from one
//            stick axis; the game uses the first while it points negative, else the second)
//   binding: up to four keys or buttons separated by commas: SDL key names ("W", "Left Shift",
//            "Space", "PageUp", ...), Mouse1..Mouse5 (left, right, middle, back, forward),
//            WheelUp, WheelDown; "" for none
//
// Menu X / Y / tabs / triggers (79-84) only act while the pause menu is open, since their keys
// also play, and for the mission scripts (the TV's volume); the other menu actions (arrows, accept, cancel) also drive the phone and prompts, which
// the mission scripts run on the pad's buttons: they also press the d-pad, A and B for the scripts
// (IS_BUTTON_PRESSED, gta4_controls.cpp). The scripts' other buttons and sticks follow the keys of
// the actions they have on the pad (kScriptButtons there), e.g. X: Jump, headlights in a vehicle.
//
// The defaults follow the PC game where it has the action; the others use the key of the on-foot
// action that shares their pad button (B: reload / melee, Y: enter / melee, X: jump / kick, ...).
// The arrow keys and the keypad's 8 / 2 / 4 / 6 are the d-pad: phone, menus, weapons on foot, radio
// in a vehicle (Keypad 8 is also Lean forward). Fire in a vehicle is the left button for both
// VehAttack and VehAttack2 (the trigger the game reads in vehicles of type 4, sub_82442D38);
// Key_VehAim (config_def.h) aims a drive-by without firing.

GTA4_ACTION( 0, NextCamera,         Button,  "V,Mouse3")
GTA4_ACTION( 1, Sprint,             Button,  "Left Shift")
GTA4_ACTION( 2, Jump,               Button,  "Space")
GTA4_ACTION( 3, Enter,              Button,  "F")
GTA4_ACTION( 4, Attack,             Button,  "Mouse1")
GTA4_ACTION( 5, Attack2,            Button,  "Mouse1")
GTA4_ACTION( 6, Aim,                Button,  "Mouse2")
GTA4_ACTION( 7, LookBehind,         Button,  "B,Mouse4")
GTA4_ACTION( 8, NextWeapon,         Button,  "WheelDown,Right,Keypad 6")
GTA4_ACTION( 9, PrevWeapon,         Button,  "WheelUp,Left,Keypad 4")
GTA4_ACTION(10, NextTargetLeft,     Button,  "Z")
GTA4_ACTION(11, NextTargetRight,    Button,  "X")
GTA4_ACTION(12, MoveLeft,           AxisNeg, "A")
GTA4_ACTION(13, MoveRight,          AxisPos, "D")
GTA4_ACTION(14, MoveUp,             AxisNeg, "W")
GTA4_ACTION(15, MoveDown,           AxisPos, "S")
GTA4_ACTION(16, LookLeft,           AxisNeg, "")
GTA4_ACTION(17, LookRight,          AxisPos, "")
GTA4_ACTION(18, LookUp,             AxisNeg, "")
GTA4_ACTION(19, LookDown,           AxisPos, "")
GTA4_ACTION(20, Duck,               Button,  "C")
GTA4_ACTION(21, PhoneTakeOut,       Button,  "Up,Keypad 8")
GTA4_ACTION(22, PhonePutAway,       Button,  "Down,Keypad 2")
GTA4_ACTION(23, Pickup,             Button,  "E")
GTA4_ACTION(24, SniperZoomIn,       AxisNeg, "WheelUp")
GTA4_ACTION(25, SniperZoomOut,      AxisPos, "WheelDown")
GTA4_ACTION(26, SniperZoomInAlt,    AxisNeg, "")
GTA4_ACTION(27, SniperZoomOutAlt,   AxisPos, "")
GTA4_ACTION(28, Cover,              Button,  "Q")
GTA4_ACTION(29, Reload,             Button,  "R")
GTA4_ACTION(30, VehMoveLeft,        AxisNeg, "A")
GTA4_ACTION(31, VehMoveRight,       AxisPos, "D")
GTA4_ACTION(32, VehMoveUp,          AxisNeg, "Keypad 8")
GTA4_ACTION(33, VehMoveDown,        AxisPos, "Keypad 5")
GTA4_ACTION(34, VehGunLeft,         AxisNeg, "")
GTA4_ACTION(35, VehGunRight,        AxisPos, "")
GTA4_ACTION(36, VehGunUp,           AxisNeg, "")
GTA4_ACTION(37, VehGunDown,         AxisPos, "")
GTA4_ACTION(38, VehAttack,          Button,  "Mouse1")
GTA4_ACTION(39, VehAttack2,         Button,  "Mouse1")
GTA4_ACTION(40, VehAccelerate,      Button,  "W")
GTA4_ACTION(41, VehBrake,           Button,  "S")
GTA4_ACTION(42, VehHeadlight,       Button,  "L")
GTA4_ACTION(43, VehExit,            Button,  "F")
GTA4_ACTION(44, VehHandbrake,       Button,  "Space")
GTA4_ACTION(45, VehHandbrakeAlt,    Button,  "")
GTA4_ACTION(46, VehHotwireLeft,     Button,  "A")
GTA4_ACTION(47, VehHotwireRight,    Button,  "D")
GTA4_ACTION(48, VehLookLeft,        Button,  "")
GTA4_ACTION(49, VehLookRight,       Button,  "")
GTA4_ACTION(50, VehLookBehind,      Button,  "C,Mouse4")
GTA4_ACTION(51, VehCinematicCamera, Button,  "R")
GTA4_ACTION(52, VehNextRadio,       Button,  "WheelDown,Period,Right,Keypad 6")
GTA4_ACTION(53, VehPrevRadio,       Button,  "WheelUp,Comma,Left,Keypad 4")
GTA4_ACTION(54, VehHorn,            Button,  "H")
GTA4_ACTION(55, VehFlyThrottleUp,   Button,  "W")
GTA4_ACTION(56, VehFlyThrottleDown, Button,  "S")
GTA4_ACTION(57, VehFlyYawLeft,      Button,  "Q")
GTA4_ACTION(58, VehFlyYawRight,     Button,  "E")
GTA4_ACTION(59, MeleeAttack1,       Button,  "Mouse1")
GTA4_ACTION(60, MeleeAttack2,       Button,  "F")
GTA4_ACTION(61, MeleeAttack3,       Button,  "Mouse1")
GTA4_ACTION(62, MeleeKick,          Button,  "Space")
GTA4_ACTION(63, MeleeBlock,         Button,  "Left Shift")
GTA4_ACTION(64, MenuDown,           Button,  "Down,Keypad 2")
GTA4_ACTION(65, MenuUp,             Button,  "Up,Keypad 8")
GTA4_ACTION(66, MenuLeft,           Button,  "Left,Keypad 4")
GTA4_ACTION(67, MenuRight,          Button,  "Right,Keypad 6")
GTA4_ACTION(76, Pause,              Button,  "Escape,P")
GTA4_ACTION(77, MenuAccept,         Button,  "Return,Keypad Enter")
GTA4_ACTION(78, MenuCancel,         Button,  "Backspace")
GTA4_ACTION(79, MenuX,              Button,  "Space")
GTA4_ACTION(80, MenuY,              Button,  "Tab")
GTA4_ACTION(81, MenuPrevTab,        Button,  "Q")
GTA4_ACTION(82, MenuNextTab,        Button,  "E")
GTA4_ACTION(83, MenuLT,             Button,  "PageDown")
GTA4_ACTION(84, MenuRT,             Button,  "PageUp")
GTA4_ACTION(85, MeleeAttack4,       Button,  "Mouse1")
