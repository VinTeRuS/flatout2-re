// Our own Lua for the in-game online room (Multiplayer > ONLINE). Written to mod.bfs on the player's device (room_mod.cpp);
// it is loaded by one appended dofile line in the player's own multiplayermenu.bed.
namespace native {

extern const int kRoomScriptVersion = 4;

extern const char* const kRoomScript = R"LUA(
-- fo2re_room.bed: online room screens (talks to the host through Network:RoomCmd, room_lua.cpp)
local function cmd(a, b)
	if Network == nil then return "" end
	return Network:RoomCmd(a, b) or ""
end

local function split(s)
	local t, pos = {}, 1
	while true do
		local i = string.find(s, "|", pos, true)
		if not i then table.insert(t, string.sub(s, pos)); break end
		table.insert(t, string.sub(s, pos, i - 1))
		pos = i + 1
	end
	return t
end

-- state(1) host(2) code(3) members(4) selfip(5) tag(6) waiting(7) pending_id(8) pending_tag(9) info(10) members...
local function status()
	local t = split(cmd("status"))
	t.state = tonumber(t[1]) or 0
	t.host = t[2] == "1"
	t.code = string.upper(t[3] or "")
	t.n = tonumber(t[4]) or 0
	t.tag = t[6] or ""
	t.pid = t[8] or "0"
	t.ptag = t[9] or ""
	t.info = t[10] or ""
	return t
end

local function wstr(s) return ConvertToWString(s) end

local shown_pid = nil
local function poll()
	local st = status()
	if st.pid == "0" or st.pid == "" then shown_pid = nil; return end
	if shown_pid == st.pid then return end
	shown_pid = st.pid
	local id = st.pid
	ShowMessageBox(SAFEPOS(154, 70), nil,
		wstr("PLAYER " .. st.ptag .. " WANTS TO JOIN - COMPARE THE CODE ON THEIR SCREEN"),
		TRANSLATOR(UI_YES), function() cmd("approve", id); shown_pid = nil end,
		TRANSLATOR(UI_NO), function() cmd("deny", id); shown_pid = nil end)
end

local wrapped = {}
local function wrapUpdate(name)
	local m = _G[name]
	if type(m) ~= "table" or wrapped[name] or type(m.update) ~= "function" then return end
	wrapped[name] = true
	local orig = m.update
	m.update = function(self, time)
		orig(self, time)
		poll()
	end
end

local function wrapAll()
	local names = { "menu_lan_modeselect", "menu_lan_results", "menu_multiplayer_optimatchresults",
		"menu_multiplayer_creategame", "menu_multiplayer_lobby", "menu_lan_creategame", "menu_fo2re_room" }
	for i = 1, table.getn(names) do wrapUpdate(names[i]) end
end

-- ---- room screen (Multiplayer > ONLINE) ----
menu_fo2re_room = CreateMenuFromTemplate("template_basic")
menu_fo2re_room.options.title = wstr("ONLINE")
menu_fo2re_room.back = function() EnterMenu("menu_multiplayer") end
local room_sig = ""
local room_autoproceed = false  -- a client that just joined goes on into the LAN flow by itself

local function roomSig(st)
	local sig = st.state .. ":" .. st.n
	for i = 11, table.getn(st) do sig = sig .. string.match(st[i], "^[^,]+,%d") end
	return sig
end

-- once the room is up, ONLINE goes on exactly like the LAN item
local function proceed()
	room_autoproceed = false
	MultiplayerMode = MPMODE_LAN
	EnterMenu("menu_lan_modeselect")
end

function menu_fo2re_room.create(self)
	self.parent:create(self)
	self:loadResources()
	local st = status()
	room_sig = roomSig(st)
	self.items = {}
	if st.state == 0 or st.state >= 3 then
		table.insert(self.items, MENUITEM(wstr("CREATE ROOM"), function() cmd("host"); EnterMenu("menu_fo2re_room") end, ICON(self, "icon_xbl_create_game")))
		table.insert(self.items, MENUITEM(wstr("JOIN BY CODE"), function() EnterMenu("menu_fo2re_code") end, ICON(self, "icon_xbl_optimatch")))
		return
	end
	if st.state == 2 then
		table.insert(self.items, MENUITEM(wstr("CONTINUE"), proceed, ICON(self, "icon_xbl_optimatch")))
	end
	if st.host and st.state == 2 then
		for i = 11, table.getn(st) do
			local ip, me = string.match(st[i], "^([^,]+),(%d)")
			if ip and me == "0" then
				local kip = ip
				table.insert(self.items, MENUITEM(wstr("KICK " .. ip), function() cmd("kick", kip) end, ICON(self, "icon_xbl_create_game")))
			end
		end
	end
	table.insert(self.items, MENUITEM(wstr("LEAVE ROOM"), function() room_autoproceed = false; cmd("leave"); EnterMenu("menu_fo2re_room") end, ICON(self, "icon_xbl_optimatch")))
end

local function roomLines(st)
	local l = {}
	if st.state == 0 then
		l[1] = "NO ROOM - CREATE ONE OR JOIN BY CODE"
	elseif st.host then
		l[1] = "ROOM CODE  " .. st.code
		l[2] = (st.state == 2) and ("PLAYERS " .. st.n .. "/8 - SHARE THE CODE") or "STARTING..."
	else
		l[1] = "ROOM  " .. st.code
		if st.state == 1 then
			l[2] = "WAITING FOR THE HOST... YOUR TAG " .. st.tag
		elseif st.state == 2 then
			l[2] = "CONNECTED - PLAYERS " .. st.n .. "/8"
		elseif st.state == 4 then
			l[2] = "YOU WERE KICKED"
		else
			l[2] = "FAILED: " .. st.info
		end
	end
	local k = 3
	for i = 11, table.getn(st) do
		local ip, me, path, rtt = string.match(st[i], "^([^,]+),(%d),(%d),(%-?%d+)")
		if ip then
			local p = (path == "1") and "DIRECT" or ((path == "2") and "RELAY" or "-")
			local who = (me == "1") and " (YOU)" or ""
			l[k] = ip .. who .. "  " .. p .. "  " .. rtt .. " MS"
			k = k + 1
		end
	end
	return l
end

function menu_fo2re_room.init(self)
	self.parent:init(self)
	GUI:SetBackgroundVideo("data/video/bg_main")
	wrapAll()
	for i = 1, 11 do
		local w = StaticText{Name = "fo2re_l" .. i, Position = POS(250, 110 + (i - 1) * 18), Size = SIZE(380, 18),
			Font = (i == 1) and fontmedium() or fontsmall(), ShowBorders = FALSE, TitleCentering = TITLE_CENTER_NONE}
		w:SetColor(GetPaletteColor(i == 1 and 4 or 1), false)
		w:SetTitle(wstr(""))
	end
end

function menu_fo2re_room.update(self, time)
	self.parent:update(self, time)
	local st = status()
	local l = roomLines(st)
	for i = 1, 11 do
		local w = W("fo2re_l" .. i)
		if w then w:SetTitle(wstr(l[i] or "")) end
	end
	if roomSig(st) ~= room_sig then EnterMenu("menu_fo2re_room"); return end
	if room_autoproceed and st.state == 2 and not st.host and not GUI:IsMenuAnimating() then proceed() end
end

function menu_fo2re_room.deinit(self)
	self.parent:deinit(self)
end

-- ---- code entry ----
menu_fo2re_code = CreateMenuFromTemplate("template_basic")
menu_fo2re_code.options.title = wstr("JOIN BY CODE")
menu_fo2re_code.back = function() EnterMenu("menu_fo2re_room") end

function menu_fo2re_code.create(self)
	self.parent:create(self)
	self:addResource("keyboard.tga", keyboard, keyboard_size)
	self:loadResources()
end

function menu_fo2re_code.init(self)
	self.parent:init(self)
	wm.SetTextInput(L"")
	local kb = VirtualKeyboard{Name = "kb", Mode = VKMODE_CHEATCODES, Font = fontmedium(), Title = wstr("ROOM CODE"), TitleFont = fontlarge(), MaxSize = 9,
		TitleResources = { self:getResource("keyboard_title_bars_tip"), self:getResource("keyboard_title_bars_main") },
		InputResources = { self:getResource("keyboard_title_bars_tip2"), self:getResource("keyboard_title_bars_main2") },
		KeyboardResources = { self:getResource("keyboard_bg_tip"), self:getResource("keyboard_bg_main") } }
	function kb.onBack(self)
		EnterMenu("menu_fo2re_room")
		playmenusound_back()
	end
	function kb.onAction(self)
		local code = ConvertFromWString(wm.GetTextInput())
		if code ~= "" then
			cmd("join", code)
			room_autoproceed = true
			EnterMenu("menu_fo2re_room")
		end
	end
	GUI:SetBackgroundVideo("data/video/bg_main")
end

function menu_fo2re_code.deinit(self)
	self.parent:deinit(self)
end

function menu_fo2re_code.update(self)
	if PC then W("kb"):ProcessKeyQueue() end
end

-- ---- the ONLINE item in the Multiplayer menu (replaces the dead GameSpy Internet item) ----
local orig_create = menu_multiplayer.create
function menu_multiplayer.create(self)
	orig_create(self)
	if not self.items then return end
	local item = MENUITEM(wstr("ONLINE"), function() EnterMenu("menu_fo2re_room") end, ICON(self, "icon_online"))
	if table.getn(self.items) >= 3 then
		self.items[2] = item
	else
		table.insert(self.items, item)
	end
end

local orig_init = menu_multiplayer.init
function menu_multiplayer.init(self)
	orig_init(self)
	wrapAll()
end
)LUA";

}  // namespace native
