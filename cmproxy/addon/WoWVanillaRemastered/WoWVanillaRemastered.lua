-- WoW Vanilla Remastered: the settings of the graphics mod (cmproxy.dll), built after the ComfyAtmosphere addon
-- (aloofbit/comfyatmosphere, GPL-3.0). Since cm-369 it takes the place of the list on the screen and the Ctrl+Shift
-- keys (the owner, 2026-10-19).
--
-- cmproxy.dll writes this addon into Interface\AddOns at every start (a file only when it is missing or differs) and
-- registers one CVar per setting, wvr..., with cmproxy.ini's value as its default. A box or a slider here calls SetCVar,
-- and the DLL reads the CVars five times a second, so a change shows at once. The client saves a CVar into Config.wtf
-- only when it differs from its default, so a setting nobody moved follows cmproxy.ini.
--
-- Without the DLL (the mod switched off in the launcher) the CVars do not exist; GetCVar then raises an error, so
-- every look goes through pcall, and the addon says nothing at all.
--
-- The DLL's news comes in wvrStatus1, wvrStatus2 and on (the last one counts): "paused=0;stage=5;broken=wvrWater,...;".
-- The key for everything (all effects on or off) goes to the DLL as "<n> pause" in wvrCommand.
--
-- Lua 5.0: the client drops this whole file if one function has more than 32 upvalues. Everything lives in the one
-- table W, so each function has W and little else.

local W = {};

W.CATEGORY = "Remastered";            -- the page under Video Options
-- Foliage since cm-370 (the owner, 2026-10-19: "more options for the foliage"): the grass's wind and
-- parting and the shade of trees and plants, as ComfyAtmosphere's own Grass and Shadows controls.
W.SECTIONS = { "Water", "Land", "Foliage", "Sky", "Light", "Shadows", "Picture" };

-- One entry per setting, in the window's order. parent: the box it depends on (indented, greyed while that is off).
W.CONTROLS = {
	{ section = "Water", cvar = "wvrWater", label = "Water",
	  desc = "The mod's own water: waves, the colour of the depth, the sky in the surface." },
	{ section = "Water", cvar = "wvrWaterSpectrum", parent = "wvrWater", label = "Wave Spectrum and Glints",
	  desc = "Waves driven by the wind, and the glint of the sun and the moon on them." },

	{ section = "Land", cvar = "wvrFarLand", label = "Far Landscape",
	  desc = "The distant land in its real colours and shape." },
	{ section = "Land", cvar = "wvrFarSea", parent = "wvrFarLand", label = "Far Sea",
	  desc = "The sea out to the horizon." },
	{ section = "Land", cvar = "wvrFarGroundColour", parent = "wvrFarLand", label = "Ground Colour from Nearby",
	  desc = "The far ground takes its colour from what the game draws near you." },
	{ section = "Land", cvar = "wvrRealTerrain", label = "Real Terrain to the View Distance",
	  desc = "The game draws its real terrain and objects as far as the view distance, not only about 1000 yards." },
	{ section = "Land", cvar = "wvrObjectsFar", label = "Objects Visible Farther",
	  desc = "Small and middle-sized objects stay in sight farther away." },
	{ section = "Land", cvar = "wvrImpostors", label = "Distant Objects as Pictures",
	  desc = "Objects past the drawing distance stand there as pictures (impostors)." },
	{ section = "Land", cvar = "wvrImpostorShortFade", parent = "wvrImpostors", label = "Short Fade to the Pictures",
	  desc = "A short fade between the models and their pictures. Off: a long one." },
	{ section = "Foliage", cvar = "wvrGrass", label = "Grass in the Wind",
	  desc = "Grass and small plants sway in the wind and part where you walk." },
	{ section = "Foliage", cvar = "frillDensity", label = "Grass Density",
	  desc = "How much grass and ground clutter the world plants. More costs frame rate. (The game's own setting.)",
	  minval = 8, maxval = 128, step = 8 },
	{ section = "Foliage", cvar = "wvrGrassWind", parent = "wvrGrass", label = "Wind Strength",
	  desc = "How strongly the wind sways the grass, in percent. 0 is still.", minval = 0, maxval = 500, step = 10 },
	{ section = "Foliage", cvar = "wvrGrassSpeed", parent = "wvrGrass", label = "Wave Speed",
	  desc = "How fast the waves run through the grass, in tenths of a yard a second.", minval = 0, maxval = 100, step = 5 },
	{ section = "Foliage", cvar = "wvrGrassWave", parent = "wvrGrass", label = "Wave Length",
	  desc = "Yards from one wave to the next. Small values sway small patches; large values make wide waves.",
	  minval = 4, maxval = 60, step = 1 },
	{ section = "Foliage", cvar = "wvrGrassLean", parent = "wvrGrass", label = "Lean",
	  desc = "How far the grass leans down the wind all the time, in percent of its sway.", minval = 0, maxval = 100, step = 5 },
	{ section = "Foliage", cvar = "wvrGrassWindDir", parent = "wvrGrass", label = "Wind Direction",
	  desc = "Where the wind blows the grass, in degrees.", minval = 0, maxval = 360, step = 15 },
	{ section = "Foliage", cvar = "wvrGrassParting", parent = "wvrGrass", label = "Parting",
	  desc = "How far the grass leans away from your character, in percent. 0 is none.", minval = 0, maxval = 150, step = 5 },
	{ section = "Foliage", cvar = "wvrGrassRadius", parent = "wvrGrass", label = "Parting Radius",
	  desc = "How far round your character the grass parts, in tenths of a yard.", minval = 5, maxval = 60, step = 5 },
	{ section = "Foliage", cvar = "wvrTreeShade", parent = "wvrSunShadows", label = "Tree Shadow Strength",
	  desc = "How dark the shadows of trees and bushes are. They still show inside the shadow of a hill or a mountain.",
	  minval = 0, maxval = 100, step = 5 },
	{ section = "Foliage", cvar = "wvrFoliageShadeSize", parent = "wvrSunShadows", label = "Foliage Shade Size",
	  desc = "The ground's grass and ferns take the shade of the ground round them, this many tenths of a yard across, so a "
		.. "plant is dark under cover and lit in the open, with no dapples on it. 0 lets the shade fall on them as it falls.",
	  minval = 0, maxval = 50, step = 1 },
	{ section = "Foliage", cvar = "wvrFoliageShadeEdge", parent = "wvrSunShadows", label = "Foliage Shade Edge",
	  desc = "How softly a plant goes from lit to dark at the edge of a shadow. Low switches it at once; high blends it.",
	  minval = 0, maxval = 50, step = 5 },
	{ section = "Foliage", cvar = "wvrFoliageSelfShade", parent = "wvrSunShadows", label = "Foliage Self Shade",
	  desc = "The ground's grass and ferns take no shade from leaves nearer than this many tenths of a yard: their own and "
		.. "their neighbours'. Higher stops a tall fern shading itself; a tree's crown higher up still shades it.",
	  minval = 0, maxval = 50, step = 1 },
	{ section = "Foliage", cvar = "wvrFoliageCreatureShadow", parent = "wvrSunShadows", label = "Creature Shadow on Foliage",
	  desc = "How much of the shadows of characters and creatures falls on the ground's grass and ferns. 0 is none.",
	  minval = 0, maxval = 100, step = 5 },

	{ section = "Sky", cvar = "wvrHaze", label = "Haze",
	  desc = "Low haze over the land that glows toward the sun. Off also takes away the zone's fog in rain, which is "
		.. "drawn with it." },
	{ section = "Sky", cvar = "wvrSkyDome", label = "Sky Gradient and Sunlight",
	  desc = "A soft sky, worked out for every pixel, with the sun's glow in it." },
	{ section = "Sky", cvar = "wvrClouds", label = "Volumetric Clouds",
	  desc = "Clouds with depth in place of the game's flat cloud sheet." },
	{ section = "Sky", cvar = "wvrCloudShadows", parent = "wvrClouds", label = "Cloud Shadows",
	  desc = "The clouds cast moving shadows on the land." },
	{ section = "Sky", cvar = "wvrStars", label = "Stars Earlier in the Evening",
	  desc = "The stars come out as the light fades, not by the game's clock." },
	{ section = "Sky", cvar = "wvrSunRays", label = "Sun Rays",
	  desc = "Rays of light from the sun past trees, roofs and mountains." },
	{ section = "Sky", cvar = "wvrSunRayStrength", parent = "wvrSunRays", label = "Sun Ray Strength",
	  desc = "How bright the rays are.", minval = 0, maxval = 100, step = 1 },
	{ section = "Sky", cvar = "wvrMoonRays", parent = "wvrSunRays", label = "Rays at Night",
	  desc = "The rays and the volumetric light at night, from the moons, in percent of their strength by day.",
	  minval = 0, maxval = 100, step = 5 },
	{ section = "Sky", cvar = "wvrRayReach", parent = "wvrSunRays", label = "Ray Reach",
	  desc = "How far from the sun or a moon you can look and still see rays, in degrees. The midday sun stands high: "
		.. "then the rays show when you look up.", minval = 45, maxval = 120, step = 5 },

	{ section = "Light", cvar = "wvrVolumetricLight", label = "Volumetric Light",
	  desc = "The haze glows where sunlight reaches it and stays dark in shade: shafts of light through trees and windows.",
	  warning = "Costs the most frame rate of these settings: the world is drawn a second time, from the sun." },
	{ section = "Light", cvar = "wvrLightStrength", parent = "wvrVolumetricLight", label = "Volumetric Light Strength",
	  desc = "How bright the lit haze is.", minval = 0, maxval = 100, step = 1 },
	{ section = "Light", cvar = "wvrLamps", label = "Lamps",
	  desc = "Lamps, lanterns and torches light what is around them and glow in the haze." },
	{ section = "Light", cvar = "wvrLampGlow", parent = "wvrLamps", label = "Lamp Glow",
	  desc = "How strongly lamps, candles and torches glow and light the walls and ground near them.",
	  minval = 0, maxval = 100, step = 1 },
	-- the lamps' own controls since cm-370 (the owner, 2026-10-19), as ComfyAtmosphere's Lamps controls
	{ section = "Light", cvar = "wvrLanternLight", parent = "wvrLamps", label = "Lantern Light",
	  desc = "How brightly lampposts, lanterns, candles and chandeliers glow and light the ground and walls near them.",
	  minval = 0, maxval = 200, step = 1 },
	{ section = "Light", cvar = "wvrTorchLight", parent = "wvrLamps", label = "Torch Light",
	  desc = "How brightly torches, braziers, campfires and the torches people carry glow and light the ground and walls "
		.. "near them. The game lights characters near them already, so at 100 they are lit twice.",
	  minval = 0, maxval = 200, step = 1 },
	{ section = "Light", cvar = "wvrIndoorLamps", parent = "wvrLamps", label = "Indoor Lamps",
	  desc = "How bright lamps, candles and fires are while you are inside a building. A room holds many lights close "
		.. "together.", minval = 0, maxval = 100, step = 1 },
	{ section = "Light", cvar = "wvrLampsByDay", parent = "wvrLamps", label = "Lamps by Day",
	  desc = "How bright lamps, candles and torches are by day, as a share of their night brightness. 0 puts them out by "
		.. "day. Inside buildings, Indoor Lamps applies instead.", minval = 0, maxval = 100, step = 1 },
	{ section = "Light", cvar = "wvrLampColour", parent = "wvrLamps", label = "Warm Lamp Colour",
	  desc = "0 lights each lamp in its own colour from the game: the Forsaken street lamps of Tirisfall and Silverpine "
		.. "glow green. 100 makes every lamp warm.", minval = 0, maxval = 100, step = 5 },
	{ section = "Light", cvar = "wvrLampDistance", parent = "wvrLamps", label = "Lamp Distance",
	  desc = "How far away lamps still glow. At 100 they fade into the fog as the game's own lamp glows do.",
	  minval = 50, maxval = 400, step = 10 },
	{ section = "Light", cvar = "wvrDarkNights", label = "Darker Nights",
	  desc = "Nights are darker, so the lamps and the moon matter." },
	{ section = "Light", cvar = "wvrNightDarkness", parent = "wvrDarkNights", label = "Night Darkness",
	  desc = "How much darker the night is, in percent.", minval = 0, maxval = 90, step = 1 },

	{ section = "Shadows", cvar = "wvrSunShadows", label = "Sun Shadows",
	  desc = "Everything casts a real shadow from the sun and the moon." },
	{ section = "Shadows", cvar = "wvrShadowsFiguresOnly", parent = "wvrSunShadows", label = "Characters Only",
	  desc = "Only characters and creatures cast them; buildings, trees and land keep the game's own shading." },
	{ section = "Shadows", cvar = "wvrSunShadowStrength", parent = "wvrSunShadows", label = "Shadow Strength",
	  desc = "How dark the shadows of buildings, trees and land are.", minval = 0, maxval = 100, step = 1 },
	{ section = "Shadows", cvar = "wvrCharShadowStrength", parent = "wvrSunShadows", label = "Character Shadow Strength",
	  desc = "How dark the shadows of characters and creatures are.", minval = 0, maxval = 100, step = 1 },
	{ section = "Shadows", cvar = "wvrAO", label = "Shadows in Corners (AO)",
	  desc = "Corners and creases where little light reaches get darker." },

	{ section = "Picture", cvar = "wvrGrade", label = "Colour Grading",
	  desc = "Contrast and colour of the finished picture." },
	{ section = "Picture", cvar = "wvrSharpen", label = "Sharpening",
	  desc = "Sharpens the finished picture." },
	{ section = "Picture", cvar = "wvrBloom", label = "Bloom",
	  desc = "Very bright things glow." },
};

W.LABEL = {};                 -- cvar -> label
for _, c in ipairs(W.CONTROLS) do
	W.LABEL[c.cvar] = c.label;
	setglobal("WVR_LABEL_" .. c.cvar, c.label);       -- the options page takes a label by its global's name
end

W.WIDTH = 320;
W.HEIGHT = 480;
W.CONTENT_WIDTH = 268;
W.CHIP_HEIGHT = 20;
W.STATUS_IDLE = 0.25;         -- seconds between looks at the DLL's news

-- pcall, because GetCVar raises an error for a CVar that does not exist.
function W.Has(name)
	local ok, value = pcall(GetCVar, name);
	return ok and value ~= nil;
end

function W.Get(name)
	local ok, value = pcall(GetCVar, name);
	if ok then
		return value;
	end
	return nil;
end

function W.DllLoaded()
	return W.Has("wvrWater");
end

function W.Say(text)
	DEFAULT_CHAT_FRAME:AddMessage("|cff66bbffWoW Vanilla Remastered|r: " .. text);
end

-- ---- the DLL's news ---------------------------------------------------------------------------------------------

W.status = { paused = false, stage = 5, broken = {} };
W.statusNext = 1;

function W.StatusParse(text)
	local s = { paused = false, stage = 5, broken = {} };
	for key, value in string.gfind(text or "", "(%w+)=([^;]*);") do
		if key == "paused" then
			s.paused = value == "1";
		elseif key == "stage" then
			s.stage = tonumber(value) or 5;
		elseif key == "broken" then
			for name in string.gfind(value, "[^,]+") do
				s.broken[name] = true;
			end
		end
	end
	return s;
end

-- True when a newer status arrived.
function W.StatusPoll()
	local got = nil;
	while W.Has("wvrStatus" .. W.statusNext) do
		got = W.Get("wvrStatus" .. W.statusNext);
		W.statusNext = W.statusNext + 1;
	end
	if got then
		W.status = W.StatusParse(got);
		return true;
	end
	return false;
end

function W.Command(verb)
	if not W.Has("wvrCommand") then
		return;
	end
	W.commandNo = (W.commandNo or math.floor(GetTime() * 10)) + 1;
	SetCVar("wvrCommand", W.commandNo .. " " .. verb);
end

-- ---- the key bindings -------------------------------------------------------------------------------------------

BINDING_HEADER_WOWVANILLAREMASTERED = "WoW Vanilla Remastered";
BINDING_NAME_WVR_WINDOW = "Open or close the settings";
BINDING_NAME_WVR_ALL = "All effects on or off";
for _, c in ipairs(W.CONTROLS) do
	if not c.minval then
		setglobal("BINDING_NAME_WVR_" .. string.upper(string.sub(c.cvar, 4)), c.label .. " on or off");
	end
end

function WoWVanillaRemastered_Toggle(cvar)
	if not W.Has(cvar) then
		return;
	end
	local on = W.Get(cvar) ~= "1";
	SetCVar(cvar, on and "1" or "0");
	UIErrorsFrame:AddMessage((W.LABEL[cvar] or cvar) .. (on and ": on" or ": off"), 1.0, 0.82, 0.0, 1.0, UIERRORS_HOLD_TIME);
	W.Refresh();
end

function WoWVanillaRemastered_AllEffects()
	if not W.DllLoaded() then
		return;
	end
	W.Command("pause");
	UIErrorsFrame:AddMessage(W.status.paused and "WoW Vanilla Remastered: on" or "WoW Vanilla Remastered: off",
		1.0, 0.82, 0.0, 1.0, UIERRORS_HOLD_TIME);
end

-- ---- the page under Video Options -------------------------------------------------------------------------------
-- As the ComfyAtmosphere addon: this client's options window is built from the table GameOptions (patch-9.mpq). An entry
-- with options is a page; each option names a CVar. Only where that table exists.

function W.PageEntries()
	local options = {};
	for _, c in ipairs(W.CONTROLS) do
		if W.Has(c.cvar) then
			local o = { name = "WVR_LABEL_" .. c.cvar, desc = c.desc, warning = c.warning, cvar = c.cvar };
			if c.minval then
				o.type = "slider";
				o.minval = c.minval;
				o.maxval = c.maxval;
				o.step = c.step;
				o.numberLabels = 1;
			else
				o.type = "checkbutton";
			end
			if c.parent then
				o.dependency = { c.parent, "1" };
			end
			table.insert(options, o);
		end
	end
	return options;
end

function W.AddPage()
	if type(GameOptions) ~= "table" or not PIXEL_SHADERS then
		return false;
	end
	for _, category in ipairs(GameOptions) do
		if category.name == W.CATEGORY then
			return true;
		end
	end
	for index, category in ipairs(GameOptions) do
		if category.name == PIXEL_SHADERS and category.options then
			table.insert(GameOptions, index + 1, { name = W.CATEGORY, options = W.PageEntries() });
			if OptionsFrame_UpdateCategories then
				OptionsFrame_UpdateCategories();
			end
			return true;
		end
	end
	return false;
end

-- ---- the window (/wvr) ------------------------------------------------------------------------------------------

W.controls = {};              -- { option, frame, label }
W.refreshing = false;

function W.Enabled(c)
	return not c.parent or W.Get(c.parent) == "1";
end

function W.SliderText(control)
	local c = control.option;
	local value = tonumber(W.Get(c.cvar)) or c.minval;
	control.label:SetText(c.label .. ": " .. math.floor(value + 0.5));
end

function W.Refresh()
	if not W.window or not W.window:IsShown() then
		return;
	end
	W.refreshing = true;
	for _, control in ipairs(W.controls) do
		local c = control.option;
		local enabled = W.Enabled(c);
		local broken = W.status.broken[c.cvar];
		if c.minval then
			control.frame:SetValue(tonumber(W.Get(c.cvar)) or c.minval);
			W.SliderText(control);
			control.frame:EnableMouse(enabled);
			control.frame:SetAlpha(enabled and 1 or 0.4);
		else
			control.frame:SetChecked(W.Get(c.cvar) == "1");
			if enabled then
				control.frame:Enable();
			else
				control.frame:Disable();
			end
			if broken then
				control.label:SetTextColor(1.0, 0.3, 0.25);
			elseif enabled then
				control.label:SetTextColor(NORMAL_FONT_COLOR.r, NORMAL_FONT_COLOR.g, NORMAL_FONT_COLOR.b);
			else
				control.label:SetTextColor(GRAY_FONT_COLOR.r, GRAY_FONT_COLOR.g, GRAY_FONT_COLOR.b);
			end
		end
	end
	if W.allBox then
		W.allBox:SetChecked(not W.status.paused);
	end
	W.refreshing = false;
end

function W.Tooltip()
	local c = this.wvrOption;
	GameTooltip:SetOwner(this, "ANCHOR_RIGHT");
	GameTooltip:SetText(c.label, 1, 1, 1);
	GameTooltip:AddLine(c.desc, NORMAL_FONT_COLOR.r, NORMAL_FONT_COLOR.g, NORMAL_FONT_COLOR.b, 1);
	if c.warning then
		GameTooltip:AddLine(c.warning, RED_FONT_COLOR.r, RED_FONT_COLOR.g, RED_FONT_COLOR.b, 1);
	end
	if W.status.broken[c.cvar] then
		GameTooltip:AddLine("It failed to start: see cmproxy.log in the cmproxy folder.", 1.0, 0.3, 0.25, 1);
	end
	GameTooltip:Show();
end

function W.TooltipHide()
	GameTooltip:Hide();
end

function W.BoxClick()
	if W.refreshing then
		return;
	end
	SetCVar(this.wvrOption.cvar, this:GetChecked() and "1" or "0");
	W.Refresh();
end

function W.SliderChanged()
	if W.refreshing then
		return;
	end
	local c = this.wvrOption;
	local value = c.minval + math.floor((this:GetValue() - c.minval) / c.step + 0.5) * c.step;
	SetCVar(c.cvar, tostring(value));
	W.SliderText(this.wvrControl);
end

-- One control at y in its section's frame; the y under it.
function W.Add(c, i, parent, y)
	local name = "WoWVanillaRemasteredControl" .. i;
	local x = c.parent and 18 or 0;
	local control = { option = c };
	if c.minval then
		local slider = CreateFrame("Slider", name, parent, "OptionsSliderTemplate");
		slider:SetWidth(W.CONTENT_WIDTH - x - 16);
		slider:SetHeight(17);
		slider:SetPoint("TOPLEFT", parent, "TOPLEFT", x + 8, y - 16);
		slider:SetMinMaxValues(c.minval, c.maxval);
		slider:SetValueStep(c.step);
		getglobal(name .. "Low"):SetText(tostring(c.minval));
		getglobal(name .. "High"):SetText(tostring(c.maxval));
		slider:SetScript("OnValueChanged", W.SliderChanged);
		slider.wvrControl = control;
		control.frame = slider;
		control.label = getglobal(name .. "Text");
		y = y - 50;
	else
		local box = CreateFrame("CheckButton", name, parent, "UICheckButtonTemplate");
		box:SetWidth(26);
		box:SetHeight(26);
		box:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y);
		control.label = getglobal(name .. "Text");
		control.label:SetText(c.label);
		box:SetScript("OnClick", W.BoxClick);
		control.frame = box;
		y = y - 28;
	end
	control.frame.wvrOption = c;
	control.frame:SetScript("OnEnter", W.Tooltip);
	control.frame:SetScript("OnLeave", W.TooltipHide);
	table.insert(W.controls, control);
	return y;
end

function W.Choose(t)
	for k = 1, table.getn(W.SECTIONS) do
		W.contents[k]:Hide();
		if k == t then
			W.chips[k].sel:Show();
			W.chips[k].text:SetTextColor(1, 1, 1);
		else
			W.chips[k].sel:Hide();
			W.chips[k].text:SetTextColor(0.7, 0.7, 0.7);
		end
	end
	W.contents[t]:Show();
	W.scroll:SetScrollChild(W.contents[t]);
	W.scroll:UpdateScrollChildRect();
	getglobal(W.scroll:GetName() .. "ScrollBar"):SetValue(0);
	W.tab = t;
	if WoWVanillaRemasteredDB then
		WoWVanillaRemasteredDB.tab = t;
	end
end

function W.ChipClick()
	W.Choose(this.wvrTab);
end

function W.Divider(y)
	local line = W.window:CreateTexture(nil, "ARTWORK");
	line:SetTexture("Interface\\DialogFrame\\UI-DialogBox-Border");
	line:SetTexCoord(0.25, 0, 0.375, 0, 0.25, 1, 0.375, 1);
	line:SetHeight(32);
	line:SetPoint("TOPLEFT", W.window, "TOPLEFT", 6, y);
	line:SetPoint("TOPRIGHT", W.window, "TOPRIGHT", -6, y);
end

-- A grey button, as Turtle's options frame draws its Defaults (from the stock art, so any client has it).
function W.GreyButton(button)
	button:SetNormalTexture("Interface\\Buttons\\UI-Panel-Button-Disabled");
	button:GetNormalTexture():SetTexCoord(0, 0.625, 0, 0.6875);
	button:SetPushedTexture("Interface\\Buttons\\UI-Panel-Button-Disabled-Down");
	button:GetPushedTexture():SetTexCoord(0, 0.625, 0, 0.6875);
	button:SetTextColor(1, 1, 1);
end

function W.Button(name, text, width, point, x)
	local b = CreateFrame("Button", name, W.window, "UIPanelButtonTemplate");
	b:SetWidth(width);
	b:SetHeight(22);
	b:SetPoint(point, W.window, point, x, 12);
	b:SetText(text);
	return b;
end

function W.Defaults()
	for _, control in ipairs(W.controls) do
		local ok, value = pcall(GetCVarDefault, control.option.cvar);
		if ok and value then
			SetCVar(control.option.cvar, value);
		end
	end
	W.Refresh();
end

function W.KeyBindings()
	if KeyBindingFrame_LoadUI then
		KeyBindingFrame_LoadUI();
	end
	if KeyBindingFrame then
		W.window:Hide();
		ShowUIPanel(KeyBindingFrame);
	end
end

function W.BuildFrame()
	local window = CreateFrame("Frame", "WoWVanillaRemasteredWindow", UIParent);
	W.window = window;
	window:SetWidth(W.WIDTH);
	window:SetHeight(W.HEIGHT);
	window:SetPoint("LEFT", UIParent, "LEFT", 40, 0);      -- the world in the middle stays in view
	window:SetFrameStrata("DIALOG");
	-- a plain dark ground (runs wvr-1/2: through the dialog box's and the tooltip's grounds the world showed too much to read)
	local ground = window:CreateTexture(nil, "BACKGROUND");
	ground:SetTexture(0.03, 0.03, 0.05, 0.9);
	ground:SetPoint("TOPLEFT", window, "TOPLEFT", 11, -12);
	ground:SetPoint("BOTTOMRIGHT", window, "BOTTOMRIGHT", -12, 11);
	window:EnableMouse(true);
	window:SetMovable(true);
	window:RegisterForDrag("LeftButton");
	window:SetScript("OnDragStart", function() this:StartMoving(); end);
	window:SetScript("OnDragStop", function() this:StopMovingOrSizing(); end);
	window:SetScript("OnShow", function() W.StatusPoll(); W.Refresh(); end);
	table.insert(UISpecialFrames, "WoWVanillaRemasteredWindow");      -- Escape closes it

	-- the border above the panels, the title and the close button above it (as ComfyAtmosphere's window)
	local rim = CreateFrame("Frame", "WoWVanillaRemasteredWindowRim", window);
	rim:SetAllPoints(window);
	rim:SetBackdrop({
		edgeFile = "Interface\\DialogFrame\\UI-DialogBox-Border",
		edgeSize = 32,
		insets = { left = 11, right = 12, top = 12, bottom = 11 },
	});
	rim:SetFrameLevel(window:GetFrameLevel() + 10);
	local header = rim:CreateTexture(nil, "ARTWORK");
	header:SetTexture("Interface\\DialogFrame\\UI-DialogBox-Header");
	header:SetWidth(320);
	header:SetHeight(64);
	header:SetPoint("TOP", window, "TOP", 0, 12);
	local title = rim:CreateFontString(nil, "OVERLAY", "GameFontNormal");
	title:SetPoint("TOP", header, "TOP", 0, -14);
	title:SetText("WoW Vanilla Remastered");
	local close = CreateFrame("Button", "WoWVanillaRemasteredWindowClose", window, "UIPanelCloseButton");
	close:SetPoint("TOPRIGHT", window, "TOPRIGHT", -3, -3);
	close:SetFrameLevel(rim:GetFrameLevel() + 1);

	-- the owner, 2026-10-12: tagged, well in sight
	local tag = window:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall");
	tag:SetPoint("TOP", window, "TOP", 0, -30);
	tag:SetTextColor(1.0, 0.6, 0.2);
	tag:SetText("Experimental - still being built, faults possible");

	-- all effects: the key for everything (Scroll Lock)
	local all = CreateFrame("CheckButton", "WoWVanillaRemasteredAll", window, "UICheckButtonTemplate");
	all:SetWidth(26);
	all:SetHeight(26);
	all:SetPoint("TOPLEFT", window, "TOPLEFT", 14, -44);
	getglobal("WoWVanillaRemasteredAllText"):SetText("All Effects");
	all:SetScript("OnClick", function() W.Command("pause"); end);
	all:SetScript("OnEnter", function()
		GameTooltip:SetOwner(this, "ANCHOR_RIGHT");
		GameTooltip:SetText("All Effects", 1, 1, 1);
		GameTooltip:AddLine("Everything of the mod at once, as Scroll Lock does. Off, the game looks as it does without "
			.. "the mod. Not kept over a restart.", NORMAL_FONT_COLOR.r, NORMAL_FONT_COLOR.g, NORMAL_FONT_COLOR.b, 1);
		GameTooltip:Show();
	end);
	all:SetScript("OnLeave", W.TooltipHide);
	W.allBox = all;
end

function W.BuildSections()
	local window = W.window;
	local top = -74;
	W.chips = {};
	local x, line = 0, 0;
	for t, word in ipairs(W.SECTIONS) do
		local chip = CreateFrame("Button", "WoWVanillaRemasteredSection" .. t, window);
		chip:SetHeight(W.CHIP_HEIGHT);
		local text = chip:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall");
		text:SetPoint("CENTER", chip, "CENTER", 0, 0);
		text:SetText(word);
		chip.text = text;
		local w = text:GetStringWidth() + 12;
		chip:SetWidth(w);
		if x > 0 and x + w > W.WIDTH - 28 then
			x = 0;
			line = line + 1;
		end
		chip:SetPoint("TOPLEFT", window, "TOPLEFT", 14 + x, top - line * W.CHIP_HEIGHT);
		x = x + w;
		local sel = chip:CreateTexture(nil, "BACKGROUND");
		sel:SetAllPoints(chip);
		sel:SetTexture(1, 0.82, 0, 0.25);
		sel:Hide();
		chip.sel = sel;
		chip:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD");
		chip.wvrTab = t;
		chip:SetScript("OnClick", W.ChipClick);
		W.chips[t] = chip;
	end
	local below = top - (line + 1) * W.CHIP_HEIGHT;
	W.Divider(below + 4);
	W.Divider(46 - W.HEIGHT);

	local scroll = CreateFrame("ScrollFrame", "WoWVanillaRemasteredScroll", window, "UIPanelScrollFrameTemplate");
	scroll:SetPoint("TOPLEFT", window, "TOPLEFT", 16, below - 8);
	scroll:SetPoint("BOTTOMRIGHT", window, "BOTTOMRIGHT", -36, 42);
	scroll:EnableMouseWheel(true);
	scroll:SetScript("OnMouseWheel", function()
		local bar = getglobal(this:GetName() .. "ScrollBar");
		bar:SetValue(bar:GetValue() - arg1 * 40);
	end);
	W.scroll = scroll;

	W.contents = {};
	local heights = {};
	for t = 1, table.getn(W.SECTIONS) do
		local content = CreateFrame("Frame", "WoWVanillaRemasteredContent" .. t, scroll);
		content:SetWidth(W.CONTENT_WIDTH);
		content:Hide();
		W.contents[t] = content;
		heights[t] = -4;
	end
	for i, c in ipairs(W.CONTROLS) do
		if W.Has(c.cvar) then
			local t = 1;
			for k, word in ipairs(W.SECTIONS) do
				if word == c.section then
					t = k;
				end
			end
			heights[t] = W.Add(c, i, W.contents[t], heights[t]);
		end
	end
	for t = 1, table.getn(W.SECTIONS) do
		W.contents[t]:SetHeight(-heights[t] + 8);
	end
end

function W.BuildButtons()
	if GetCVarDefault then
		local defaults = W.Button("WoWVanillaRemasteredDefaults", DEFAULTS or "Defaults", 80, "BOTTOMLEFT", 14);
		W.GreyButton(defaults);
		defaults:SetScript("OnClick", W.Defaults);
	end
	local keys = W.Button("WoWVanillaRemasteredKeys", "Key Bindings", 96, "BOTTOM", 0);
	W.GreyButton(keys);
	keys:SetScript("OnClick", W.KeyBindings);
	local done = W.Button("WoWVanillaRemasteredDone", CLOSE or "Close", 80, "BOTTOMRIGHT", -14);
	done:SetScript("OnClick", function() W.window:Hide(); end);
end

function W.Build()
	W.BuildFrame();
	W.BuildSections();
	W.BuildButtons();
	local t = WoWVanillaRemasteredDB and WoWVanillaRemasteredDB.tab or 1;
	if t < 1 or t > table.getn(W.SECTIONS) then
		t = 1;
	end
	W.Choose(t);
	-- ShaguTweaks' dark mode darkens frames as it loads; this one comes later and asks for the same
	if ShaguTweaks and ShaguTweaks.DarkenFrame then
		ShaguTweaks.DarkenFrame(W.window);
	end
	W.window:Hide();
end

function WoWVanillaRemastered_ToggleWindow()
	if not W.DllLoaded() then
		W.Say("the mod is not running (switch it on in the launcher's Mods tab), so there are no settings to show.");
		return;
	end
	if not W.window then
		W.Build();
	end
	if W.window:IsShown() then
		W.window:Hide();
	else
		W.window:Show();
	end
end

SLASH_WOWVANILLAREMASTERED1 = "/wvr";
SLASH_WOWVANILLAREMASTERED2 = "/remastered";
SlashCmdList["WOWVANILLAREMASTERED"] = function()
	WoWVanillaRemastered_ToggleWindow();
end;

-- ---- start and end ----------------------------------------------------------------------------------------------

W.wait = 0;
function W.OnUpdate()
	W.wait = W.wait - arg1;
	if W.wait > 0 then
		return;
	end
	W.wait = W.STATUS_IDLE;
	if W.StatusPoll() or (W.window and W.window:IsShown()) then
		W.Refresh();
	end
end

function W.OnEvent()
	if not W.DllLoaded() then
		return;               -- the mod is off: say nothing (this folder stays when the launcher switches it off)
	end
	if event == "PLAYER_LOGOUT" then
		SetCVar("wvrCommand", "");      -- its default, so Config.wtf does not keep it
		return;
	end
	if not WoWVanillaRemasteredDB then
		WoWVanillaRemasteredDB = {};
	end
	W.AddPage();
	W.StatusPoll();
	W.frame:SetScript("OnUpdate", W.OnUpdate);
	if not WoWVanillaRemasteredDB.hinted then
		WoWVanillaRemasteredDB.hinted = 1;
		W.Say("its settings are in /wvr and under Video Options > " .. W.CATEGORY .. ". The Ctrl+Shift keys are gone: "
			.. "set your own in Key Bindings > WoW Vanilla Remastered.");
	end
end

W.frame = CreateFrame("Frame");
W.frame:RegisterEvent("VARIABLES_LOADED");
W.frame:RegisterEvent("PLAYER_LOGOUT");
W.frame:SetScript("OnEvent", W.OnEvent);
