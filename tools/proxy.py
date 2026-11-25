# Puts the research proxy (proxy\cmproxy.cpp) into a client, or takes it out again.
#   py tools\proxy.py build                         proxy\build.bat (the DLL) and the two water shaders
#   py tools\proxy.py install [--client <folder>] [section.key=value ...]
#        cmproxy.dll and the compiled shaders go into the folder cmproxy of the game folder,
#        cmproxy.ini is written there and dlls.txt gets the line "cmproxy\cmproxy.dll" (ssloader.dll
#        loads what is listed there, by a path from the game folder). A client laid out the old way
#        (everything next to WoW.exe, until 2026-10-12) is brought over: its cmproxy.ini moves into
#        the folder, its old files go. Nothing of the client is replaced: d3d9.dll (DXVK) stays the
#        launcher's file. Example:
#          py tools\proxy.py install water.debug=2 water.tune0=0.8 log.captureEvery=500
#   py tools\proxy.py remove [--client <folder>]    all of that out again
#   py tools\proxy.py status [--client <folder>]
#   py tools\proxy.py collect <run folder>          moves cmproxy.log and the frame files into a run folder
#   py tools\proxy.py bundle <folder> --version <name> [--profile <ini or client folder>]
#        the files as the launcher carries them (launcher\resources\gfx), with their checksums
#   py tools\proxy.py publish --version <name> [--profile <ini or client folder>]
#        offers this build to the launchers through the website backend (website\downloads\gfx):
#        launchers from 1.2.16 on fetch and install it by themselves - publishing is deploying
# Without --client the working copy (_ClientModding\client) is meant. In another client an install
# keeps the values of a cmproxy.ini that is already there (the player may have tuned them) unless
# they are named on the command line or --fresh is given.
import glob, hashlib, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
CM = os.path.dirname(HERE)
WORKING_COPY = os.path.join(CM, 'client')
# The source folder: proxy\ unless CM_PROXY_DIR names another one (relative to _ClientModding or absolute) -
# the water session works in its own copy of the folder (2026-10-14), so that half-finished states of two
# sessions never end up in one build.
PROXY = os.path.join(CM, os.environ.get('CM_PROXY_DIR') or 'proxy')
DLL = 'cmproxy.dll'
FOLDER = 'cmproxy'                 # in the game folder: the DLL, its shaders, cmproxy.ini, cmproxy.log (see cmdir.py)
LINE = FOLDER + '\\' + DLL          # what dlls.txt names
BUILT = os.path.join(PROXY, 'out', DLL)
FXC = r'C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x86\fxc.exe'
SHADERS = [('water_vs.hlsl', 'vs_3_0', 'cmproxy_water_vs.bin'), ('water_grid_vs.hlsl', 'vs_3_0', 'cmproxy_water_grid_vs.bin'),
           ('water_ps.hlsl', 'ps_3_0', 'cmproxy_water_ps.bin'), ('water_depth_ps.hlsl', 'ps_3_0', 'cmproxy_water_depth_ps.bin'),
           ('far_vs.hlsl', 'vs_3_0', 'cmproxy_far_vs.bin'), ('far_ps.hlsl', 'ps_3_0', 'cmproxy_far_ps.bin'),
           ('air_vs.hlsl', 'vs_3_0', 'cmproxy_air_vs.bin'), ('air_ps.hlsl', 'ps_3_0', 'cmproxy_air_ps.bin'),
           ('rays_ps.hlsl:Mask', 'ps_3_0', 'cmproxy_rays_mask_ps.bin'), ('rays_ps.hlsl:Blur', 'ps_3_0', 'cmproxy_rays_blur_ps.bin'),
           ('rays_ps.hlsl:Add', 'ps_3_0', 'cmproxy_rays_add_ps.bin'),
           ('probe_ps.hlsl:Sample', 'ps_3_0', 'cmproxy_probe_sample_ps.bin'), ('probe_ps.hlsl:Reduce', 'ps_3_0', 'cmproxy_probe_reduce_ps.bin'),
           ('hud_ps.hlsl', 'ps_3_0', 'cmproxy_hud_ps.bin'), ('label_ps.hlsl', 'ps_3_0', 'cmproxy_label_ps.bin'),
           ('dome_vs.hlsl', 'vs_3_0', 'cmproxy_dome_vs.bin'), ('dome_ps.hlsl', 'ps_3_0', 'cmproxy_dome_ps.bin'),
           ('clouds_ps.hlsl:March', 'ps_3_0', 'cmproxy_clouds_march_ps.bin'), ('clouds_ps.hlsl:Lay', 'ps_3_0', 'cmproxy_clouds_lay_ps.bin'),
           ('cloudfront_ps.hlsl', 'ps_3_0', 'cmproxy_clouds_front_ps.bin'), ('shadow_ps.hlsl', 'ps_3_0', 'cmproxy_shadow_ps.bin'),
           ('shade_ps.hlsl:Gather', 'ps_3_0', 'cmproxy_shade_gather_ps.bin'), ('shade_ps.hlsl:Apply', 'ps_3_0', 'cmproxy_shade_apply_ps.bin'),
           ('post_ps.hlsl:Bright', 'ps_3_0', 'cmproxy_post_bright_ps.bin'), ('post_ps.hlsl:Down', 'ps_3_0', 'cmproxy_post_down_ps.bin'),
           ('post_ps.hlsl:Up', 'ps_3_0', 'cmproxy_post_up_ps.bin'), ('post_ps.hlsl:Final', 'ps_3_0', 'cmproxy_post_final_ps.bin'),
           ('top_ps.hlsl:Sample', 'ps_3_0', 'cmproxy_top_sample_ps.bin'), ('top_ps.hlsl:Reduce', 'ps_3_0', 'cmproxy_top_reduce_ps.bin'),
           ('fog_ps.hlsl', 'ps_3_0', 'cmproxy_fog_ps.bin'), ('cast_ps.hlsl', 'ps_2_0', 'cmproxy_cast_ps.bin')]
# The impostors (proxy_imp\, 2026-10-15, the impostor design notes): their shaders, placements and settings only in
# a source folder that has them - a build of another one (proxy\, the water session's copy) is not asked for files it lacks.
IMPOSTORS = os.path.exists(os.path.join(PROXY, 'shaders', 'imp_vs.hlsl'))
if IMPOSTORS:
    SHADERS += [('imp_vs.hlsl', 'vs_3_0', 'cmproxy_imp_vs.bin'), ('imp_ps.hlsl', 'ps_3_0', 'cmproxy_imp_ps.bin'),
                ('imp_far_vs.hlsl', 'vs_3_0', 'cmproxy_imp_far_vs.bin'), ('imp_far_ps.hlsl', 'ps_3_0', 'cmproxy_imp_far_ps.bin'),
                ('imp_probe_vs.hlsl', 'vs_3_0', 'cmproxy_imp_probe_vs.bin'), ('imp_probe_ps.hlsl', 'ps_3_0', 'cmproxy_imp_probe_ps.bin')]
    # zone A (phase 4): only for a tree that has them
    if os.path.exists(os.path.join(PROXY, 'shaders', 'imp_near_vs.hlsl')):
        SHADERS += [('imp_near_vs.hlsl', 'vs_3_0', 'cmproxy_imp_near_vs.bin'), ('imp_near_ps.hlsl', 'ps_3_0', 'cmproxy_imp_near_ps.bin')]
# the far meshes of the largest buildings (decision 8, 2026-10-19): only for a tree that has them
IMP_MESHES = IMPOSTORS and os.path.exists(os.path.join(PROXY, 'shaders', 'imp_mesh_vs.hlsl'))
if IMP_MESHES:
    SHADERS += [('imp_mesh_vs.hlsl', 'vs_3_0', 'cmproxy_imp_mesh_vs.bin'), ('imp_mesh_ps.hlsl', 'ps_3_0', 'cmproxy_imp_mesh_ps.bin')]
# the corners at half size evened out ([shade] aoSmooth, 2026-10-27, the owner's grass flicker): only for a tree that has it
AOSMOOTH = os.path.exists(os.path.join(PROXY, 'shaders', 'shade_ps.hlsl')) and 'float4 Smooth(' in open(os.path.join(PROXY, 'shaders', 'shade_ps.hlsl'), encoding='utf-8', errors='replace').read()
if AOSMOOTH:
    SHADERS += [('shade_ps.hlsl:Smooth', 'ps_3_0', 'cmproxy_shade_smooth_ps.bin')]
# (key, value, what it is) - the notes go into cmproxy.ini as comments: the file is the players'
# manual, so they are plain English. The same numbers are TUNE_DEFAULT in cmproxy.cpp.
SETTINGS = [
    ('log.captureEvery', '0', None),
    ('log.captureMax', '8', None),
    ('dxvk.amd', '1', '1 = DXVK reports an AMD card internally (needed for the water with anti-aliasing); the game still sees the real card'),
    # cm-374 (2026-10-19, the 60 fps, the performance notes)
    ('dxvk.gpuWait', '0', '0 = the game no longer waits after each frame until the graphics card has finished it: CPU and graphics card work at the same time, clearly more frames per second (44 -> 70 fps at one measured spot); 1 = as the game does (gxFixLag). Only with DXVK; takes effect at once'),
    ('dxvk.frameLatency', '1', "how many frames the CPU may be ahead of the graphics card at most (DXVK d3d9.maxFrameLatency; 0 = DXVK's own choice). Takes effect at the next start"),
    ('dxvk.latencySleep', '1', "1 = DXVK holds the CPU back until the next frame is needed: keys and mouse arrive as fast as with the game's wait loop, at the same number of frames per second; 0 = without. Takes effect at the next start"),
    ('water.enable', '1', '1 = the proxy draws the water, 0 = the game does'),
    ('water.toggleKey', '145', "key that switches ALL of the proxy's effects off and on again together in the game (Windows key code: 145 Scroll Lock, 19 Pause, 122 F11; 0 = none)"),
    ('water.geometry', '1', '1 = waves as real geometry on a finer grid, 0 = only in the lighting (flat surface)'),
    ('water.debug', '0', None),
    ('water.depth', '1', None),
    ('water.tune0', '1.5', 'waves: strength (0 = smooth)'),
    ('water.tune1', '1.0', 'waves: size (2 = twice as long)'),
    ('water.tune2', '1.0', 'waves: speed'),
    ('water.tune3', '0.4', 'how strongly the waves distort the ground under water'),
    ('water.tune4', '0.65', 'reflection: strength (0 = none)'),
    ('water.tune5', '1.0', 'sun glitter: strength'),
    ('water.tune6', '0.6', 'shore: over how many yards of water depth the edge fades in softly'),
    ('water.tune7', '0.8', 'murkiness: how fast the ground disappears with depth (higher = sooner)'),
    ('water.tune8', '0.65', 'colour: how far the zone colour is pulled toward the tint below (0 = zone colour, 1 = only the tint)'),
    ('water.tune9', '0.08', 'tint: red'),
    ('water.tune10', '0.36', 'tint: green'),
    ('water.tune11', '0.50', 'tint: blue'),
    ('water.tune12', '1.3', 'colour strength (1 = unchanged, 0 = grey)'),
    ('water.tune13', '1.0', 'light shining through the wave crests against the sun (0 = off)'),
    ('water.tune14', '0.75', 'brightness of the body of water (smaller = darker)'),
    ('water.tune15', '0.3', 'reflection: how strongly the waves distort it (0 = smooth mirror)'),
    ('water.tune16', '0.35', 'geometry: wave height (0 = flat, 1 = as high as the lighting shows them)'),
    ('water.tune17', '4.0', 'geometry: from how many yards of water depth the waves have their full height (shallow water stays calm)'),
    ('water.tune18', '1.0', 'shore foam: strength (0 = none, 1 = pale and half transparent, 2 = opaque)'),
    ('water.tune19', '0.9', 'shore foam: up to how many yards of water depth it reaches (varies along the coast around this value)'),
    ('water.tune20', '0.07', 'wash on the shore: by how many yards the water level rises and falls there (0 = off)'),
    ('water.tune21', '6.0', 'wash on the shore: seconds for one rise and fall'),
    ('water.tune22', '1.0', 'ripples (the fine ripple normal map in two layers): strength, 0 = off'),
    ('water.tune23', '0', 'short straight waves (5.6 yd and shorter - their crossing draws the diamond pattern on the water): strength, 0 = off'),
    ('water.tune24', '1.0', 'chop (many short irregular waves, no diamond pattern): strength, 0 = off'),
    ('water.tune25', '0', 'chop: how much it goes with the big waves (1 = rough on the crests, calm in the troughs, and carried along by them; 0 = the same everywhere)'),
    ('water.tune26', '0', 'folds on the big waves (soft lines that follow their shape and run with them): strength, 0 = off'),
    ('water.spectrum', '1', '1 = wave spectrum (computed anew every frame, no patterns) and the glint of the sun or moon disc where the clock puts it; 0 = the water as until cm-347 (chop and ripple texture). Key Ctrl+Shift+O'),
    ('water.sunSize', '2.5', 'glint: radius of the sun disc in degrees - this is how wide the path of light on the water gets'),
    ('water.moonSize', '4.0', "glint: radius of the moon disc in degrees (the HD pack's moon is big)"),
    ('water.moonLight', '0.6', 'glint: brightness of the moon compared with the sun'),
    ('water.longLight', '0.35', 'glint: how much of the slope of the long waves (the geometry) the glint feels (1 = full slope: the path winds and breaks up)'),
    ('water.chopA', '0.004', 'spectrum: slope of the waves from 6.5 to 0.6 yd (variance; more = rougher, wider path of light)'),
    ('water.chopB', '0.003', 'spectrum: slope of the waves from 0.6 to 0.075 yd (variance)'),
    ('water.rough', '0.0004', 'spectrum: roughness below the finest wave (variance; more = softer, bigger sparkles)'),
    ('water.sparkle', '0.5', 'spectrum: how much of the averaged-out waves becomes roughness (1 = all: a soft shimmer far off; 0 = none: hard sparkles up to the horizon)'),
    ('water.wind', '50', 'spectrum: wind direction in degrees (world axes; 45 = toward the sun)'),
    ('water.spreadA', '8', 'spectrum: how closely the coarse waves follow the wind (higher = closer, longer crests across the wind)'),
    ('water.spreadB', '4', 'spectrum: the same for the fine waves'),
    ('water.clearDepth', '4.37', 'clarity: down to this water depth in yards the ground shows through (4.37 yd = 4 m), weaker with depth, red first; opaque below that. 0 = the old murkiness (tune7)'),
    ('water.clear', '0.75', 'clarity: how clear the water is where it is shallowest (1 = crystal clear, 0 = opaque)'),
    ('water.clearReach', '150', 'clarity: up to this many yards from the camera the ground shows through fully, from twice that not at all (from high up you see no sea floor)'),
    ('depth.nearPlane', '1.0', "near plane in yards (until cm-371 it was called nearclip, at 0.33): farther out = more exact depth in the distance, less flicker on shallow water and shores; whatever is nearer to the camera than this plane is cut off (0 = the game's, 0.1; 0.01 to 1)"),
    ('far.enable', '0', "research: 1 = the proxy colours the far landscape (the coarse terrain beyond the view distance) itself - with the world's fog, light and shade and ground mist; 0 = as the game does, in one colour"),
    ('far.relief', '1.0', 'far landscape: light and shade on the slopes (0 = one colour, 1 = full)'),
    ('far.mistHeight', '60', 'far landscape: ground mist, thins out over this many yards of height'),
    ('far.mist', '0.5', 'far landscape: ground mist, density at sea level (0 = none)'),
    ('far.groundR', '0.42', 'far landscape: colour of the ground without light and fog, red'),
    ('far.groundG', '0.34', 'green'),
    ('far.groundB', '0.28', 'blue'),
    ('far.probe', '1', 'far landscape: 1 = its ground colour comes from the picture (from the distant real terrain, slowly follows the area); 0 = the fixed colour groundR/G/B'),
    ('far.map', '1', 'far landscape: 1 = its ground colour comes from the map of the continent (the minimap of every tile, scaled down; Azeroth and Kalimdor); where the map has no picture, and on all other maps, probe or groundR/G/B still applies. 0 = off'),
    ('far.mapRelief', '0.4', "far landscape where the map gives the colour: this much of its own light and shade on the slopes (relief) stays - the minimap already has its shading baked in (0 = only the map's, 1 = all of its own on top)"),
    ('far.mapBright', '1.0', 'far landscape: brightness of the map colours (1 = as the minimap; light and fog are added as usual)'),
    ('far.mapRock', '0.7', 'far landscape: steep slopes become rock-coloured instead of taking the colour of their edge (the map is a top view: grass on top, the wall below cannot be seen). 0 = off, 1 = full'),
    ('far.mapKeep', '0.25', 'far landscape with the map: at least this much of its colour comes through haze and ground fog (both become full after a few thousand yards and would leave only the colour of the air; 0 = as before, 1 = no haze on it at all)'),
    ('far.ring', '1', 'far landscape with the map: 1 = around the camera (about 4 km in every direction) a four times finer map (128 instead of 32 pixels per tile, about 4 yards per pixel), blending softly into the coarse one at its edge; 0 = only the coarse one'),
    ('far.mapFade', '2000', 'far landscape with the map: at the view distance it has the fog of the real terrain in front of it; only over this many yards behind that does its map colour come out, up to mapKeep (a soft transition instead of an edge)'),
    ('far.sea', '1', 'far landscape: 1 = where its ground lies below sea level, the sea surface stands (height 0); 0 = only the ground. The far landscape itself knows no water'),
    ('far.seaR', '0.10', 'far landscape: colour of the distant sea without light and fog, red'),
    ('far.seaG', '0.26', 'green'),
    ('far.seaB', '0.33', 'blue'),
    ('far.near', '1.0', "far landscape: at which share of the view distance its grid begins (1 = as the game, 33 yards before the view distance; 0.5 = already at half - it then stands behind the real terrain and fills the stretch where the game no longer draws real terrain). For this the proxy writes a number into the game's memory while it runs"),
    ('far.fogAtClip', '1.0', 'far landscape: share of the fog reached at the view distance (1 = as the game: full there; 0.6 = only 60 percent there, the rest closes over the far landscape). Only takes effect where the light data let the fog reach the view distance'),
    ('far.hazeLength', '2500', 'far landscape: the remaining fog beyond the view distance closes over about this many yards'),
    ('air.enable', '0', 'research: 1 = haze that lies low and glows toward the sun, as a pass over the finished world (outdoors only)'),
    ('air.density', '0.0012', 'haze: density per yard at the base height'),
    ('air.height', '35', 'haze: over this many yards of height it falls to a third'),
    ('air.below', '20', 'haze: with follow=1 the base height lies this many yards below the camera (with follow=0: a fixed height in the world)'),
    ('air.follow', '3', 'haze, where the base height (the top of the haze layer) comes from: 3 = from the height data of the map around the camera (700 yards around) - as high as the low, wide ground lies there, plus lift; does not depend on where you look. 2 = the same measured from the picture (as until 2026-10-11; changes with the view, for instance looking down at the ground). 1 = it hangs on the camera (below says how far beneath it). 0 = a fixed height from below'),
    ('air.lift', '10', 'haze, with follow=2 and 3: the top of the layer lies this many yards above the low ground in the picture (smaller or negative = a flatter layer, more sticks out)'),
    ('air.fill', '0.5', 'haze, with follow=2 and 3: plus this share of the relief (the distance between the low ground and the mean height of everything in the picture). 0 = only lift: thin ground fog; 0.5 = the valleys are half full; 1 = up to the mean height'),
    ('air.far', '0.0002', 'haze: thin air over everything, density per yard (0 = none). It makes distant ridges fade with distance, also what stands above the haze layer: 0.0002 = about 40 percent at 2500 yards, about 63 at 5000'),
    ('air.tint', '1.0', "haze: how much the distant haze takes on the colour of the sky just above the horizon (0 = the zone's fog colour everywhere; then it hardly shows in front of fogged terrain)"),
    ('air.rise', '0.08', 'haze: how far above the horizon the sky colour is taken (0.08 = just under 5 degrees)'),
    ('air.skyFrom', '1', "haze, where this sky colour comes from: 1 = from the zone's own sky colours (without clouds, the same from every direction). 0 = from the picture of the sky (as until 2026-10-11: clouds at the horizon then draw streaks of colour down over the land, and looking down the haze falls back to the fog colour)"),
    ('air.zone', '1', "haze: 1 = its density follows the zone's fog (417 / the zone's fog end in yards: Durotar 100 percent, Mulgore with 1333 yards 31 percent), so that clear zones stay clear; 0 = equally dense everywhere"),
    ('air.layer', '1', 'haze: 1 = evenly dense below the base height (the deeper something lies in the layer, the more haze in front of it: the terrain stands out); 0 = as until 2026-10-10: ever denser downward, everything below the base height equally bright'),
    ('air.sun', '0.82', 'haze: how strongly it glows toward the sun (0 = not at all)'),
    ('air.sky', '0.45', 'haze: share on the sky (band of haze at the horizon)'),
    ('air.most', '0.85', 'haze: at most this much per pixel'),
    ('air.nearFrom', '30', 'haze: none nearer than this many yards'),
    ('air.nearTo', '120', '... and full from here'),
    ('air.debug', '0', 'test pictures: 1 amount of haze, 2 height and place, 3 distance / sky / far landscape, 4 the same with the distance in 10-yard steps up to 2550 (as drawn), 5 as 4 after the holes in the ground are closed'),
    ('rays.enable', '0', 'research: 1 = sun rays past everything that stands in front of the sky (outdoors only, only when the sun is in the picture or just beside it)'),
    ('rays.strength', '0.33', 'sun rays: strength'),
    ('rays.length', '1.0', 'sun rays: how far they reach (share of the way to the sun that each pixel searches)'),
    ('rays.keep', '0.98', 'sun rays: how slowly they fade with distance (0.9 short, 0.98 long)'),
    ('rays.tight', '400', 'sun rays: how tight the halo around the sun is that they come from (larger = tighter)'),
    ('rays.near', '12', 'sun rays: how close to the sun they stay (0 = in the whole picture; 12 = still half at 20 degrees from the sun, nothing left at 45 degrees)'),
    ('rays.gain', '8', 'sun rays: how strongly the weak shafts (light through narrow gaps) are lifted'),
    ('rays.test', '0', 'for testing: 1 = the light does not come from the sun but from a fixed place in the picture (testX, testY from 0 to 1, top left = 0 0)'),
    ('rays.testX', '0.5', None),
    ('rays.testY', '0.4', None),
    ('rays.debug', '0', 'test picture: 1 = only the rays, four times stronger'),
    ('far.reach', '0', "how far the far landscape is drawn, in yards (0 = as the game: view distance + 528; 30000 reaches across a whole continent, at most 50000). The proxy writes the number into the game's memory while it runs and lets the game draw as many tiles of the far landscape as the number needs (on its own it takes only 3 tiles around the loaded area, about 4000 yards)"),
]
SETTINGS += [
    ('keys.mod', '3', 'keys in the game, one per effect: which modifier keys must be held with them (1 Ctrl + 2 Shift + 4 Alt; 3 = Ctrl+Shift). What a key switches is then also written here in the file'),
    ('keys.water', '112', 'key: water (Windows key code: 112 = F1 to 123 = F12; 0 = none)'),
    ('keys.far', '113', 'key: far landscape'),
    ('keys.sea', '114', 'key: far sea'),
    ('keys.probe', '115', 'key: ground colour of the far landscape from the picture'),
    ('keys.air', '116', 'key: haze'),
    ('keys.rays', '117', 'key: sun rays'),
    ('keys.test', '118', 'key: ray test with a fixed light source'),
    ('keys.list', '119', 'key: show and hide the list of switches (119 = F8); when hidden it disappears at once'),
    ('keys.world', '120', 'key: real terrain and objects up to the view distance (120 = F9)'),
    ('keys.stars', '122', 'key: stars earlier in the evening (122 = F11)'),
    ('keys.objects', '121', 'key: objects visible farther (121 = F10)'),
    ('keys.fog', '123', "key: the zone's fog farther away (123 = F12)"),
    ('keys.dome', '71', 'key: sky with a soft gradient and sunlight (71 = G; letters: 65 = A to 90 = Z)'),
    ('keys.clouds', '74', 'key: clouds with volume (74 = J)'),
    ('keys.shadows', '89', 'key: cloud shadows on the ground (89 = Y)'),
    ('keys.ao', '73', 'key: shadows in corners and where things stand, AO (73 = I)'),
    ('keys.hills', '190', 'key: shadows of mountains and hills (190 = period)'),
    ('keys.fogblend', '78', 'key: fog blend, far end and near start (78 = N)'),
    ('keys.sunshadow', '188', 'key: sun shadows by shadow map (188 = comma)'),
    ('keys.sunall', '75', 'key: sun shadows from everything or only from characters (75 = K; switches shadow.casters between 2 and 1)'),
    ('keys.around', '77', 'key: sun shadows also from what stands outside the picture (77 = M; switches shadow.around between 0 and the last value)'),
    ('keys.grade', '67', 'key: colour grading (67 = C)'),
    ('keys.sharpen', '88', 'key: sharpening (88 = X)'),
    ('keys.bloom', '66', 'key: bloom (66 = B)'),
    ('sky.moon', '1', "moon: 1 = while the stars follow the times below (stars = 1), the moon rises and sets with them - above the horizon from starsFrom to starsGone, highest at midnight as in the game. 0 = the game's times (about 22:15 to 03:30)"),
    ('sky.stars', '0', "1 = the stars show by the four times below instead of the game's (the game fades them in only from 22:30 to 24:00 and out from 03:00 to 04:30)"),
    ('sky.dome', '0', '1 = the proxy works out the colour of the sky for every pixel itself, from the same six colours of the zone as the game: a soft gradient without kinks and colour steps, plus the light of the sun in the air and the twilight arch'),
    ('sky.domeGlow', '1.0', 'sky: strength of the sunlight around the sun and on its side of the sky (0 = none)'),
    ('sky.domeArch', '1.0', 'sky: strength of the twilight arch (the horizon glows toward a low sun; 0 = none)'),
    ('sky.domeSmooth', '5', "sky: how far the kinks at the colour rings are rounded (0 = exactly the game's gradient, at most 20)"),
    ('sky.domeGrain', '1.0', 'sky: fine noise against colour steps (0 = none, 1 = half a colour step)'),
    ('sky.clouds', '0', "1 = the proxy's own clouds: a cloud layer with volume, lit by the sun, instead of the game's flat cloud sheet. Amount and colours come from the zone's light data. Costs frames per second"),
    ('sky.shadows', '0', "1 = the proxy's clouds cast shadows on land and water that move with them (only with sky.clouds=1 and only outdoors)"),
    ('sky.shadowDark', '0.45', 'cloud shadows: how dark a full shadow is (0 = none, 1 = black)'),
    ('sky.cloudsFront', '1', 'clouds: 1 = a cloud that stands in front of a mountain or of the far landscape is also drawn in front of it (depth test against the finished picture; a peak that reaches into the cloud layer disappears in it); 0 = all clouds lie behind the world as until cm-308; 2 = test picture'),
    ('sky.cloudCover', '1.0', "clouds: amount (factor on the zone's cloud density; 0 = none, 2 = twice as full)"),
    ('sky.cloudDensity', '1.0', 'clouds: how dense and opaque they are'),
    ('sky.cloudBase', '600', 'clouds: bottom of the layer, yards above sea level (it always stays at least 150 yards above the camera)'),
    ('sky.cloudTop', '1100', 'clouds: top of the layer'),
    ('sky.cloudTint', '0.5', "clouds: how much they take on the zone's cloud colours (0 = white in the sunlight, 1 = wholly the zone's colours, in Durotar a brownish red)"),
    ('sky.cloudWind', '10', 'clouds: how fast they drift, yards per second'),
    ('sky.cloudPart', '4', 'clouds: they are worked out in a picture this much smaller than the screen (4 = a quarter of the width and height; 2 = sharper and four times as costly)'),
    ('sky.cloudSize', '1.0', 'clouds: size of the shapes (2 = twice as big)'),
    ('sky.cloudLight', '1.0', 'clouds: strength of the sunlight on them'),
    ('sky.cloudChange', '240', 'clouds: over this many seconds the amount and the cloud colours follow the data of another zone (240 = four minutes; 0 = at once, as until 2026-10-11). At the start and after a teleport at once'),
    ('sky.cloudFade', '7000', 'clouds: distant clouds fade over about this many yards toward the horizon'),
    ('sky.cloudNight', '3', 'clouds: how much more they cover at night, so that the stars do not shine through thin clouds (0 = as by day; 3 = a cloud that lets a third through by day lets an eightieth through at night)'),
    ('sky.rainFrom', '0.4', 'rain closes the sky: from this rain strength on the clouds close (the server: light rain up to 0.4, medium up to 0.7, heavy above; below it the sky stays as before)'),
    ('sky.rainFull', '0.7', '... and from this strength on the sky is fully closed (rainFull <= rainFrom = off). Snow and sandstorms change nothing'),
    ('sky.rainCover', '2', "... how full it is then (1 = as full as a zone's cloud data can make it, with gaps; 2 = closed). The cloud shadows on the ground go along"),
    ('sky.starsFrom', '20.5', 'stars: from this hour they fade in'),
    ('sky.starsFull', '21.5', '... and from here they are fully there'),
    ('sky.starsUntil', '4.5', 'stars: full until this hour in the morning'),
    ('sky.starsGone', '5.5', '... and gone from here. The four times must rise through the day: Until < Gone < From < Full <= 24'),
    ('world.reach', '0', '1 = the game draws its real terrain and its objects as far as the view distance says. On its own it stops at 1067 yards of view depth (32 depth slices of 33 yards), however high the view distance is set; the proxy makes the slices deeper to match while it runs. Costs frames per second: more is drawn'),
    ('world.objects', '0', '1 = rocks, bushes, fences, crates and other small and middle-sized objects stay visible farther. The game fades them out by size and distance alone, however high the view distance is set: up to 0.5 yards radius at 50 yards, up to 2.5 at 125, up to 7 at 200; only what is larger stands as far as its terrain. The proxy multiplies the three distances while it runs. Costs frames per second'),
    ('world.objectsReach', '3', 'objects: the multiple of the three distances (1 = as the game; 3 = 150, 375 and 600 yards; at most 20)'),
    ('world.names', '1', '1 = the names above characters stay free of haze, shadows, AO and sun rays (they are drawn into a picture of their own and laid over the finished picture only afterwards); 0 = as until cm-308'),
    ('fog.enable', '0', "1 = the zone's fog reaches farther (reach). The game then works with the longer fog itself, terrain textures included (for this the proxy makes it read a number of its own at two places in its code while it runs). The view distance is still the end; under water the game's fog stays"),
    ('fog.reach', '1.5', "fog: the multiple of the zone's fog distance (1 = as the game; 1.5 = start and end one and a half times as far, Durotar 626 instead of 417 yards; 0.2 to 10). The proxy's haze follows the fog end (air.zone) and gets thinner with it"),
    ('fog.blend', '0', 'fog blend (works on its own, also with enable=0; takes reach for the end): 1 = the fog still begins where it begins in the game (Durotar 228 yards) and grows from there to the far end - a long soft transition over the real terrain. 0 = start and end both move out (Durotar at reach 3: clear up to 683 yards, then fog up to 1250)'),
    ('fog.low', '0.003', 'fog blend, ground fog: density per yard in the hollows (0 = none; 0.003 = about 70 percent over 400 yards in a hollow). It lies dense low down and thins out upward; with distance it stands higher. Only with blend=1'),
    ('fog.lowHeight', '25', 'ground fog: over this many yards of height near the camera it falls to a third (smaller = flatter, only the hollows)'),
    ('fog.lowRise', '400', 'ground fog: over every this many yards of distance it rises by its own height (at 400 yards twice as high, at 800 three times). Smaller = the thinning upward disappears sooner'),
    ('fog.lowFrom', '100', 'ground fog: none nearer than this many yards; beyond that it fades in'),
    ('fog.lowMost', '0.92', 'ground fog: at most this much per pixel'),
    ('fog.lowBase', '0', 'ground fog: its base height lies this many yards above the low ground of the surroundings (negative = lower)'),
    ('fog.lowSky', '0.3', 'ground fog: share on the sky (0 = the sky stays clear, 1 = full; at full the distant ridges disappear against a sky of the same colour)'),
    ('fog.lowTest', '0', None),
    ('fog.blendStart', '1.0', 'fog blend: where the fog begins, as a multiple of its start in the game (1 = as in the game; 0.5 = half as far away, 0 = right at the camera; 2 = twice as far, at most as far as without the blend)'),
    ('fog.atmo', '1', 'one haze for everything: 1 = the fog of the game and of the far landscape step back almost wholly, fog blend and ground fog are off, and the haze lies over everything - sky-coloured in the distance, brighter toward the sun, thinner with height, every ridge a little paler than the one in front of it. For this it sets values of [far], [fog] and [air] itself (whatever they say there); 0 = the values of this file'),
    ('fog.atmoFar', '0.0004', 'one haze for everything: thin air over everything, density per yard (more = the ridges fade sooner; 0.0004 = about 60 percent at 2500 yards)'),
    ('fog.atmoDensity', '0.0006', 'one haze for everything: density per yard at the ground (the haze layer over the terrain)'),
    ('fog.atmoHeight', '120', '... and over this many yards of height it falls to a third'),
    ('shade.ao', '0', 'test: 1 = darkness in corners and where things stand on the ground (ambient occlusion), from the depth picture; has nothing to do with the sun, outdoors only'),
    ('shade.aoDark', '0.7', 'AO: how dark (0 = nothing, 1 = a fully covered corner turns black)'),
    ('shade.aoSize', '1.2', 'AO, narrow kind (only with aoWide=0): how far around each point it looks, in yards'),
    ('shade.aoWide', '2.5', 'AO, wide kind: the shadow is darkest in the corner and fades out evenly over this many yards (0 = the narrow kind as until cm-308: a thin dark line in the corner)'),
    ('shade.aoHalf', '1', 'AO: 1 = worked out at half resolution and scaled up by depth at edges - the same look for a good third of the work (at 2560x1440 5.2 -> 2.1 ms); 0 = full resolution as until cm-373'),
    ('shade.hills', '0', 'test: 1 = mountains and hills cast shadows, long in the morning and evening (from the heights of the far landscape that the game keeps in memory for the whole map; one value every 33 yards, so soft and without trees and buildings)'),
    ('shade.hillsDark', '0.4', 'hill shadows: how dark'),
    ('shade.test', '0', 'test pictures: 1 = all three as grey without the picture, 2 = only AO, 3 = only sun shadows (shadow map), 4 = only hill shadows, 5 = how well the height data fit the ground (white = fits), 6 = what the game lit each pixel with (grey sun, red without sun: interiors and what stands in them, green grass and terrain)'),
    ('shade.classes', '1', "1 = the proxy notes for every pixel in which light the game drew it: interiors of buildings and what stands in them get no sun shadows (they have their own fixed light), grass takes the shadow like the ground below it, and indoors the shadows in corners (AO) stay - so nothing changes at the door any more. For this the proxy has the game create its depth buffer with a stencil part; takes effect only after the next start of the game. 0 = as until cm-319: indoors the whole pass switches off"),
    ('post.grade', '1', '1 = colour grading of the finished picture: a little more contrast along a curve that leaves black and white where they are and runs out softly toward both; a little more colour where there is little; plus a fine noise against colour steps. Names above heads and the interface stay untouched. Works everywhere, also in buildings and caves'),
    ('post.contrast', '0.05', 'colour grading: contrast - the middle tones are lifted and run out softly toward white, black and white stay (0 = unchanged, 0.05 = slight: outdoors the picture gets about 5 percent brighter, 0.1 = strong; at most 0.14)'),
    ('post.black', '0.015', 'colour grading: how far the dark tones are lowered as well (0 = not at all; 0.05 = clearly deeper shadows, dark rooms and the night then get darker)'),
    ('post.colour', '0.12', 'colour grading: colour - more saturation where there is little; what is already saturated stays (0 = unchanged, negative = paler)'),
    ('post.gamma', '1.0', 'colour grading: gamma (1 = unchanged, larger = brighter in the middle tones, smaller = darker)'),
    ('post.bright', '1.0', 'colour grading: brightness as a factor (1 = unchanged)'),
    ('post.grain', '1.0', 'fine noise against colour steps in sky and haze, in half colour steps (0 = none)'),
    ('post.sharpen', '1', '1 = light sharpening of the finished picture; goes by the contrast around each pixel (hardly at hard edges, so that no halos form)'),
    ('post.sharpness', '0.4', 'sharpening: strength from 0 (very light) to 1 (strong)'),
    ('post.bloom', '1', '1 = bloom: what is very bright (sun, fire, glitter on the water) glows softly into its surroundings'),
    ('post.bloomStrength', '0.8', 'bloom: strength (0 = none)'),
    ('post.bloomFrom', '0.82', 'bloom: from which brightness something glows (0 to 1; smaller = more glows, also bright ground and sky)'),
    ('post.bloomKnee', '0.15', 'bloom: over which span above that it sets in (small = hard, large = soft)'),
    ('post.test', '0', 'test pictures: 1 = only what the bloom adds; 2 = left half of the picture without the three effects, right half with them'),
    ('shadow.enable', '0', "1 = real sun shadows: the proxy draws the shadow casters (casters) a second time from the sun's point of view into a depth picture (shadow map) and darkens what is hidden from there. Outdoors only and only with sun: below 12 degrees the shadows fade, below 4 degrees there are none (on Kalimdor the game clock runs 12 hours apart from the clock on the wall)"),
    ('shadow.casters', '1', 'sun shadows, who casts them: 1 = only creatures, NPCs and players; buildings, trees and rocks keep the shadows the game bakes into the terrain - for this the proxy switches them on in the game itself (video option terrain shadows) while it runs; 2 = everything, also buildings, trees and rocks (more costly: every draw of the world runs twice), the proxy then takes the baked shadows away itself (baked)'),
    ('shadow.moving', '3', 'sun shadows, only with casters=1: what moves faster than this many yards per second casts shadows as well - birds, windmill sails (0 = none of it; smaller = also slow things like swaying trees and flags, which costs more again)'),
    ('shadow.range', '150', 'sun shadows: reach of the far shadow map in yards around the camera (20 to 1000). Larger = farther but coarser: the map always has the same number of pixels'),
    ('shadow.near', '25', 'sun shadows: reach of the near shadow map in yards (0 = none). It has as many pixels as the far one and makes the shadows nearby sharp, above all those of characters; smaller = sharper'),
    ('shadow.around', '150', 'sun shadows: 1 or more = the game also draws what stands outside the picture and can cast shadows into it (toward the sun, beside and behind the camera). The number is the longest shadow length in yards this holds for; it reckons with things up to 60 yards high, with casters=1 up to 12. 0 = as the game: only what is in the picture casts shadows, and when turning, shadows come and go at the edge of the picture. For this the proxy has the game sort things out with a view cone that begins farther back while the sun shadows are drawn. Costs frames per second, most with the sun behind you'),
    ('shadow.lowest', '25', 'sun shadows: the light of the shadows never stands lower than this many degrees above the horizon (the hill shadows too) - in the evening, at night and in the morning the shadows stay as long as at this angle instead of growing without end or going missing. 25 = a shadow is a good twice as long as the thing is high. 0 = no fixed angle: below 12 degrees the shadows fade, below 4 degrees there are none (as until 2026-10-12)'),
    ('shadow.moon', '1', 'sun shadows: 1 = at night the light of the shadows comes from the moon where it stands higher than the fixed angle (lowest) - from about 23:00 to shortly before 02:00 game time, 55 degrees high at midnight. It stands in the same quarter of the sky as the sun. 0 = at night only the fixed angle'),
    ('shadow.readable', '1','sun shadows, only with casters=2: 1 = the proxy has the game create its refill buffers readable. At times the game draws parts of buildings from such buffers (after a camera turn, for instance); only from readable ones can the proxy take them over as shadow casters, otherwise the building then loses its shadow. Takes effect only after the next start of the game; 0 = as the game creates them'),
    ('shadow.baked', '1', 'sun shadows, only with casters=2, what happens to the shadows the game bakes into the terrain while everything casts sun shadows: 1 = the proxy takes them away where its own shadows reach and leaves them beyond that - they fade in over the same stretch over which the sun shadows fade out (the last 12 percent of range, so at 150 from 132 to 150 yards); 2 = it takes them away everywhere (as until 2026-10-12); 0 = it leaves them as they are'),
    ('shadow.landCasts', '1', 'sun shadows, only with casters=2: 1 = the terrain casts shadows too - a hill shades its far side and the ground behind it, and the shadow of a character on the hilltop joins the shadow of the hill instead of lying alone on the meadow behind the slope. For this the proxy switches off the coarse form of distant terrain blocks in the game while it runs (video option "Level of Detail"): otherwise the shadows jump when a block changes its form. 0 = the terrain casts none (as until cm-338). It receives shadows in both cases. Was called terrain until cm-338'),
    ('shadow.blob', '0', "sun shadows: 1 = the game's round shadow blot under characters stays; 0 = it is left out while the sun shadows are drawn"),
    ('shadow.size', '4096', 'sun shadows: edge length of the shadow map in pixels (1024, 2048, 4096, 8192)'),
    ('shadow.dark', '0.3', 'sun shadows: how dark (0 = nothing, 1 = black)'),
    ('shadow.turned', '0', 'sun shadows on surfaces turned away from the light (the backs of characters, trees, houses): 0 = none added - the game already draws them darker on its own, they stay as bright as without the mod; 1 = full shadow on top as until cm-319 (characters then look very dark); in between, a share of it'),
    ('shadow.land', '1', 'sun shadows on the terrain: 1 = the ground takes every shadow fully, also where it slopes away from the light - a shadow runs on down a slope; 0 = as cm-320 to cm-336, only as far as the surface faces the light (on slopes shadows then ended at the edges of the terrain triangles: corners and jags, cut-off shadows of characters). Needs shade.classes=1'),
    ('shadow.soft', '1.5', 'sun shadows: how soft the edge is, in pixels of the shadow map (0 = hard)'),
    ('shadow.bias', '0.10', 'sun shadows: every spot is moved this many yards toward the sun before the map is asked (too small = stripes on surfaces, too large = shadows come loose from the foot of things)'),
    ('shadow.log', '0', None),
    ('keys.hold', '0', '1 = the list is on the screen, 0 = it is hidden (its key switches this)'),
    ('keys.flash', '6', 'the hidden list shows for this many seconds after a key press, so that you see what was switched (0 = not at all)'),
    ('keys.hint', '1', '1 = the list shows for a few seconds when the world first appears'),
    ('keys.drag', '1', "1 = the list can be moved with the mouse (hold the left button on the list and drag; for this the proxy hooks in front of the game's window messages and keeps only these clicks for itself). 0 = not; takes effect at the next start"),
    ('keys.listX', '0.5', 'where the list stands: its middle from the left (0 to 1); when it is moved with the mouse the proxy writes the value'),
    ('keys.listY', '0.04', '... and its top edge from the top (0 to 1)'),
    ('keys.anywhere', '0', None),
    ('far.tiles', '0', None),
    ('log.sky', '0', None),
    ('log.air', '0', None),
    ('log.burst', '0', None),
    ('log.perf', '0', None),
    ('log.prof', '0', None),
    ('log.memory', '1', "1 = every 600 frames a line about the game's address space (free, largest free piece, what takes it up); 0 = none (2026-10-26)"),
    ('shadow.what', '0', None),
    ('shadow.dump', '0', None),
    ('sky.cloudLod', '0', None),
    ('keys.press', '0', None),
    ('keys.pressNo', '0', None),
]
if IMPOSTORS:
    SETTINGS += [
        ('impostor.enable', '0', 'impostors (being built, phase 4): 1 = trees, objects and buildings stand as pictures where the game fades them out (zone A, under the fading model) and behind the end of its world on the far landscape (zone B, up to reach). The proxy holds the placements (cmproxy_imp_0.bin / _1.bin) and loads the pictures (cmproxy_atlas_0.bin / _1.bin) into the graphics card page by page'),
        ('impostor.shortFade', '1', 'impostors, fade band (decision 10, both to switch between): 1 = short - where pictures lie under the fading models, the game fades them out over its own 10 / 25 / 50 yd, objectsReach stretches only the distances (fewer single draws); 0 = long as without impostors (softest transition, more costly). Only with pictures; classes without pictures (below minSize) stay long'),
        ('impostor.test', '0', "impostors, test picture instead of the pictures: 1 = a coloured box where an impostor would stand - orange: the game has faded the model out, yellow: it is fading it out (zone A), blue (models) and violet (buildings): behind the end of the game's world on the far landscape (zone B); 2 = plus wire frames around what the game still draws itself; 3 = the pictures, plus each model's picture beside every model the game draws whole (to compare light and shape); 0 = the pictures"),
        ('impostor.fogTest', '0', None),
        ('impostor.reach', '4000', 'impostors: how far, in yards on the ground from the camera (at most 30000)'),
        ('impostor.minSize', '3', 'impostors: models with a smaller radius (yards, times the scale of the placement) get no picture (the owner on 2026-10-15: 3 - not fences, crates, signs and small plants, but bushes from middle size up and all trees); below 3 there are no pictures in the atlas'),
        ('impostor.most', '200000', 'impostors: at most this many in the list (the nearest; the log says how many were dropped)'),
        ('keys.impostor', '85', 'key: impostors (85 = U)'),
        ('keys.impfade', '76', 'key: impostors, fade band short or long (76 = L)'),
        ('test.impCycle', '0', None),
        ('test.impVs20', '0', None),
        ('test.impFadeAB', '0', None),
        ('test.impNoCap', '0', None),
    ]
if IMP_MESHES:
    SETTINGS += [
        ('impostor.meshes', '1', 'impostors, very large buildings (decision 8): 1 = Stormwind and other buildings of 150 yd radius or more stand behind the end of the game world as the real 3D shape of their outside (cmproxy_farmesh_0.bin / _1.bin), with the light and fog of the far landscape; 0 = as pictures like the rest'),
        ('impostor.meshTest', '0', None),
        ('test.meshCycle', '0', None),
    ]
sys.path.insert(0, HERE)
import bls


def fnv(b):
    h = 2166136261
    for c in b:
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h


def ocean_hashes():
    """Hashes of the ps_2_0 code of every ocean0_s.bls we know: the stock one and our built variants."""
    out = []
    files = [os.path.join(CM, 'patches', 'water', 'orig', 'Shaders_Pixel_ocean0_s.bls')] + glob.glob(os.path.join(CM, 'patches', 'water', 'out', '*', 'ocean0_s.bls'))
    for f in files:
        try:
            out.append('%08x' % fnv(bls.Bls(open(f, 'rb').read()).profiles[4][0].code))
        except Exception:
            pass
    return sorted(set(out))


def sha(path):
    return hashlib.sha1(open(path, 'rb').read()).hexdigest()[:12]


def is_proxy(path):
    return os.path.exists(path) and b'cmproxy (research)' in open(path, 'rb').read()


# ---- dlls.txt: one DLL per line; only our line is added or taken out ----
def read_dlls(client):
    path = os.path.join(client, 'dlls.txt')
    raw = open(path, 'rb').read().decode('utf-8-sig') if os.path.exists(path) else ''
    eol = '\n' if '\n' in raw and '\r\n' not in raw else '\r\n'
    return path, [l for l in raw.replace('\r\n', '\n').split('\n')], eol


def write_dlls(path, lines, eol):
    while lines and not lines[-1].strip(): lines.pop()
    if not lines:
        if os.path.exists(path): os.remove(path)
        return
    with open(path, 'wb') as f: f.write((eol.join(lines) + eol).encode('utf-8'))


def ours(line):
    """a line of dlls.txt that names the proxy: where it lies now, or next to WoW.exe as until 2026-10-12"""
    return line.strip().lower().replace('/', '\\') in (DLL, LINE.lower())


def listed(lines):
    return any(l.strip().lower().replace('/', '\\') == LINE.lower() for l in lines)


def where(client):
    """the folder the proxy's files are in: cmproxy, or the game folder itself in a client laid out the old way"""
    new = os.path.join(client, FOLDER)
    return new if os.path.isdir(new) else client


def read_ini(path):
    """section.key -> value of an existing cmproxy.ini."""
    out, section = {}, None
    if not os.path.exists(path): return out
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.strip()
        if line.startswith('[') and line.endswith(']'): section = line[1:-1]
        elif section and '=' in line and not line.startswith((';', '#')):
            k, v = line.split('=', 1)
            out['%s.%s' % (section, k.strip())] = v.split(';', 1)[0].strip()
    return out


def status(client):
    print('client: %s' % client)
    for name in ('d3d9.dll', os.path.join(FOLDER, DLL), DLL, 'dxvk_d3d9.dll'):
        p = os.path.join(client, name)
        if os.path.exists(p):
            print('  %-20s %8d bytes  %s  %s%s' % (name, os.path.getsize(p), sha(p), 'the proxy' if is_proxy(p) else '', ' (the old place, next to WoW.exe)' if name == DLL else ''))
        elif name != DLL:
            print('  %-20s -' % name)
    path, lines, eol = read_dlls(client)
    print('  dlls.txt: %s' % ' | '.join(l for l in lines if l.strip()))
    ini = os.path.join(where(client), 'cmproxy.ini')
    if os.path.exists(ini):
        v = read_ini(ini)
        print('  cmproxy.ini: ' + ' '.join('%s=%s' % (k.split('.', 1)[1], v[k]) for k in v if k.startswith('water.') and k != 'water.ps'))
    log = os.path.join(where(client), 'cmproxy.log')
    if os.path.exists(log): print('  cmproxy.log: %d lines' % len(open(log, errors='replace').read().splitlines()))


# Data files that go along with the shaders: the far terrain's continent maps (tools\farcolour.py makes
# them; the launchers take only .dll, .bin and .ini, so a .dds travels as .bin)
DATA = [(os.path.join(CM, 'patches', 'farcolour', 'Azeroth.dds'), 'cmproxy_far_map0.bin'),
        (os.path.join(CM, 'patches', 'farcolour', 'Kalimdor.dds'), 'cmproxy_far_map1.bin'),
        (os.path.join(CM, 'patches', 'farcolour', 'Azeroth_ring.bin'), 'cmproxy_far_ring0.bin'),
        (os.path.join(CM, 'patches', 'farcolour', 'Kalimdor_ring.bin'), 'cmproxy_far_ring1.bin')]
# where the far land is water (tools\farwater.py; only for a source folder whose far_vs.hlsl reads it)
FARWATER = 'waterTex' in open(os.path.join(PROXY, 'shaders', 'far_vs.hlsl'), encoding='utf-8', errors='replace').read() if os.path.exists(os.path.join(PROXY, 'shaders', 'far_vs.hlsl')) else False
if FARWATER:
    SETTINGS += [('far.waterMap', '1', "far sea: 1 = the far landscape is water only where the terrain tiles have water, and at that water's own height (lakes also above sea level; dry hollows below it stay land - Un'Goro, Thousand Needles, Silithus, parts of Mulgore); 0 = everything below height 0 is sea, as until 2026-10-15")]
    DATA += [(os.path.join(CM, 'patches', 'farcolour', 'Azeroth_water.bin'), 'cmproxy_far_water0.bin'),
             (os.path.join(CM, 'patches', 'farcolour', 'Kalimdor_water.bin'), 'cmproxy_far_water1.bin')]
# A file larger than the launcher takes (it drops the whole offer for one over 64 MiB: launcher\src\main\modules\
# gfxCore.ts, parseGfxOffer) goes in parts of PART bytes, <stem>_0.bin, _1.bin, ... - byte ranges of the file, read
# again as one by the proxy (ImpAtlasFile in cmproxy.cpp). SPLIT: part name -> (file, offset, length).
PART = 60 * 1024 * 1024
SPLIT = {}


def parts(src, stem):
    n = max(1, -(-os.path.getsize(src) // PART)) if os.path.exists(src) else 1
    for k in range(n): SPLIT['%s_%d.bin' % (stem, k)] = (src, k * PART, PART)
    return [(src, '%s_%d.bin' % (stem, k)) for k in range(n)]


# the impostors' placements per continent (tools\impplace.py makes them) and their pictures (impbake.py), in parts
if IMPOSTORS:
    DATA += [(os.path.join(CM, 'patches', 'impostor', 'imp_0.bin'), 'cmproxy_imp_0.bin'),
             (os.path.join(CM, 'patches', 'impostor', 'imp_1.bin'), 'cmproxy_imp_1.bin')]
    DATA += parts(os.path.join(CM, 'patches', 'impostor', 'atlas_0.bin'), 'cmproxy_atlas_0')
    DATA += parts(os.path.join(CM, 'patches', 'impostor', 'atlas_1.bin'), 'cmproxy_atlas_1')
if IMP_MESHES:
    DATA += [(os.path.join(CM, 'patches', 'impostor', 'farmesh_0.bin'), 'cmproxy_farmesh_0.bin'),
             (os.path.join(CM, 'patches', 'impostor', 'farmesh_1.bin'), 'cmproxy_farmesh_1.bin')]
# The HD tiles (proxy_hd\, 2026-10-16: Blackrock Mountain at the .adt's own detail behind the real terrain; made by
# tools\hdtiles.py): their shaders, file and settings only in a source folder that has them.
HDTILES = os.path.exists(os.path.join(PROXY, 'shaders', 'hd_vs.hlsl'))
if HDTILES:
    SHADERS += [('hd_vs.hlsl', 'vs_3_0', 'cmproxy_hd_vs.bin'), ('hd_ps.hlsl', 'ps_3_0', 'cmproxy_hd_ps.bin')]
    SETTINGS += [('far.hd', '1', 'HD tiles: 1 = Blackrock Mountain stands behind the real terrain in full resolution (a height every 4 yards, lava, a picture from the ground textures) instead of as the coarse far landscape (every 33 yards); 0 = the coarse one there too'),
                 ('far.hdTest', '0', 'for test runs only: 1 = the HD tiles in a signal colour (turquoise), 2 = only their picture without light and fog')]
    DATA += [(os.path.join(CM, 'patches', 'hdtiles', 'Azeroth_hd.bin'), 'cmproxy_far_hd0.bin')]
# The haze like the owner's reference picture (the haze session's source folder, 2026-10-16: his way b, the zone's sky
# colour; the game's glow soft into white): its shader and settings only in a source folder that has them.
HAZE = os.path.exists(os.path.join(PROXY, 'shaders', 'glow_ps.hlsl'))
if HAZE:
    SHADERS += [('glow_ps.hlsl', 'ps_2_0', 'cmproxy_glow_ps.bin')]
    _gone = {'fog.atmoFar': 'no longer used (since 2026-10-16: atmoAir)', 'fog.atmoDensity': 'no longer used (since 2026-10-16: atmoGround)'}
    SETTINGS = [(k, v, _gone.get(k, note)) for k, v, note in SETTINGS]
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'fog.atmoHeight') + 1
    SETTINGS[_at:_at] = [
        ('fog.atmoAir', '0.0002', "one haze for everything: thin air over everything, density per yard, before the zone's share (atmoZone) is applied (more = the distant ridges fade sooner)"),
        ('fog.atmoGround', '0.0008', "one haze for everything: density per yard at the ground (the haze layer over the terrain), before the zone's share is applied"),
        ('fog.atmoZone', '0.5', "one haze for everything: how much the zone's fog counts - share = (417 / the zone's fog end) to the power of atmoZone (0 = the same haze everywhere; 0.5: Thunder Bluff 0.56, Durotar 1; 1 = fully)"),
        ('fog.atmoMost', '0.5', 'one haze for everything: at most this much on land and on everything that stands on it (the sky keeps its own share; 1 = distant things may disappear wholly in the sky colour)'),
        ('fog.atmoSat', '0.85', "one haze for everything: the haze keeps this much of the sky's colour (1 = wholly the zone's sky colour, 0 = a grey of the same brightness)"),
        ('fog.atmoLift', '1.1', 'one haze for everything: the haze brings this much light against the light it takes (1 = a plain mix; more = distant things get a little brighter and keep their relief)'),
        ('fog.atmoRise', '0.17', "one haze for everything: how far above the horizon the haze takes the colour of the zone's sky (0.17 = about 10 degrees; 0.08 = 5 degrees, where it is mostly the lowest colour band, in Thunder Bluff a warm grey)"),
        ('fog.atmoAloft', '100', 'one haze for everything, from the air: over this many yards of height above the ground under the camera the haze changes over to the state of cm-360 (less haze, land and sea keep their colour; the first 30 yards count as ground)'),
        ('fog.atmoMostFar', '8000', 'one haze for everything: from about this many yards on the cap (atmoMost) lets go for land and sea alike, wholly toward the horizon - sea and sky merge without a line, coasts do not stand out as if cut out (0 = never)'),
        ('fog.atmoRain', '3', 'one haze for everything, in rain: the haze is this many times as dense in the strongest rain (in between by the strength: light, medium and heavy blend into one another; 1 = rain changes nothing)'),
        ('fog.atmoRainMost', '0.85', '... it then takes at most this much of the land (instead of atmoMost)'),
        ('fog.atmoRainSat', '0.4', "... it then keeps this much of the sky's colour (grey rain haze)"),
        ('fog.atmoSand', '4', 'one haze for everything, in a sandstorm: this many times as dense in the strongest storm (in between by the strength; 1 = changes nothing). Snow changes nothing'),
        ('fog.atmoSandMost', '0.9', '... it then takes at most this much of the land'),
        ('fog.atmoSandColour', '0.7', "... it then takes on this much of the zone's fog colour (the dust) instead of the sky colour"),
        ('fog.atmoFog', '1', "one haze for everything, fog in rain: 1 = in rain land and sea go into the zone's fog colour (the look F12 gave before cm-361), full at atmoFogRainLight yards in light rain down to atmoFogRainHeavy in heavy rain; no rain, no fog; weaker high up; 0 = off"),
        ('fog.atmoFogMost', '0.9', '... at most this much fog (1 = distant things disappear wholly in the fog colour)'),
        ('fog.atmoFogRainLight', '1333', '... in light rain (strength up to 0.40, as [sky] rainFrom) the fog is full at this many yards'),
        ('fog.atmoFogRainHeavy', '417', '... in heavy rain (from 0.70, as [sky] rainFull) at this many yards; in between by the strength'),
        ('fog.atmoFogReach', '1','... both this many times as far (1 = as set)'),
        ('fog.atmoFogFade', '8', '... it takes this many seconds to come when rain begins and to go when it ends (as the game blends its rain)'),
        ('fog.atmoFogSky', '0', "... this much of the haze's colour (sky) instead of the zone's fog colour (0 = wholly the fog colour)"),
    ]
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'post.grade') + 1
    SETTINGS[_at:_at] = [('post.glowSoft', '1', "with the colour grading (grade): 1 = the game's glow (Full Screen Glow) runs out softly into white instead of cutting bright colours off - the sky keeps its gradient; 0 = the game's glow as before")]
# The low sun (2026-10-26, the owner: looking into it the whole sky round it was white): the dome lays the sun's light on
# softly, the game's glow lifts less round the sun - only for a source folder whose proxy knows them.
SUNSOFT = 'domeSoft' in open(os.path.join(PROXY, 'cmproxy.cpp'), encoding='utf-8', errors='replace').read() if os.path.exists(os.path.join(PROXY, 'cmproxy.cpp')) else False
if SUNSOFT:
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'sky.domeArch') + 1
    SETTINGS[_at:_at] = [
        ('sky.domeSoft', '0.5', 'sky: up to this brightness (0 to 1) the light of the sun comes fully onto the sky; above it, it runs out softly up to domeTop instead of cutting off at white - the sky around a low sun keeps its gradient; 0 = cut off as until cm-375'),
        ('sky.domeTop', '0.6', "sky: the light of the sun makes the sky at most this bright (0 to 1; where the sky is already brighter itself, nothing is added) - more would be lifted to white by the game's glow around the sun; 1 = up to white")]
    if HAZE:
        _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'post.glowSoft') + 1
        SETTINGS[_at:_at] = [
            ('post.glowSun', '1.0', "with glowSoft: how much less the game's glow lifts bright colours right at the sun (0 to 1), less farther away, nothing from sunRadius on; 0 = as until cm-375")]
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'post.bloomKnee') + 1
    SETTINGS[_at:_at] = [
        ('post.bloomSun', '1.0', 'bloom: how much less of it on open sky right at the sun (0 to 1), less farther away, nothing from sunRadius on - there it only laid white on an almost white sky; glitter on the water and land under the sun as before; 0 = as until cm-375'),
        ('post.sunRadius', '1.0', 'glowSun and bloomSun apply up to this far from the sun (in picture heights)')]
# The game's allocator (2026-10-27, the owner's crash in flight): its big blocks get pieces of their own size - only for a
# source folder whose proxy knows it.
EXACT = 'exactFrom' in open(os.path.join(PROXY, 'cmproxy.cpp'), encoding='utf-8', errors='replace').read() if os.path.exists(os.path.join(PROXY, 'cmproxy.cpp')) else False
if EXACT:
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'log.memory') + 1
    SETTINGS[_at:_at] = [
        ('memory.exactFrom', '256', 'memory of the game: blocks of this many KB and more get a piece of their own of exactly their size (the way the game itself places its largest blocks) instead of lying in its 32 MB arenas rounded up to the next power of two - in flight about 300 MB more free address space against the crash "not enough memory resources"; 0 = as the game (2026-10-27)')]
# The sharpening off edges in depth (2026-10-27, the owner's video: the grass at Goldshire flickered as the camera moved) -
# only for a source folder whose proxy knows it.
EDGES = 'sharpenEdges' in open(os.path.join(PROXY, 'cmproxy.cpp'), encoding='utf-8', errors='replace').read() if os.path.exists(os.path.join(PROXY, 'cmproxy.cpp')) else False
if EDGES:
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'post.sharpness') + 1
    SETTINGS[_at:_at] = [
        ('post.sharpenEdges', '1', 'sharpening: 1 = not across edges in depth - the edges of grass blades and leaves against what lies behind them stay untouched; there the sharpening drew light and dark fringes that shimmered with every camera move (grass at Goldshire, 2026-10-27); textures on surfaces are still sharpened. 0 = as until cm-377')]
if AOSMOOTH:
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'shade.aoHalf') + 1
    SETTINGS[_at:_at] = [
        ('shade.aoSmooth', '1', 'AO at half resolution (aoHalf 1): 1 = smoothed before it is laid on - otherwise the shading in corners was noisy with every move, in the grass it showed as flicker (2026-10-27); 0 = as cm-374 to cm-379')]
# The ground maps (2026-10-16, tools\groundmap.py): the far land's colour out of the ground textures instead of the
# minimap, once with Project Reforged's (r: patch-E.mpq) and once with Turtle's own; the proxy takes the pair that
# matches whether Data\patch-E.mpq is there. Only for a source folder whose proxy knows them.
GROUND = 'cmproxy_far_gmap' in open(os.path.join(PROXY, 'cmproxy.cpp'), encoding='utf-8', errors='replace').read() if os.path.exists(os.path.join(PROXY, 'cmproxy.cpp')) else False
if GROUND:
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'far.mapRelief') + 1
    SETTINGS[_at:_at] = [
        ('far.ground', '1', "far landscape with the map: 1 = the colour from the tiles' ground textures (without light, 256 pixels per tile in the fine ring, about 2 yards per pixel) - with Project Reforged its textures, without it Turtle's, the module detects this itself; 0 = from the minimap as until cm-361"),
        ('far.groundRelief', '1', 'far landscape with the ground texture map: this much of its own light and shade on the slopes (1 = fully, like the real terrain; the map has no shading baked in)'),
        ('far.groundRock', '0', 'far landscape with the ground texture map: how far steep surfaces turn grey to rock (0 = not at all: the map already has the rock textures of the cliffs; mapRock 0.7 applies to the minimap, which shows cliffs in the colour of their edge)')]
    SETTINGS = [(k, v, note.replace('(128 instead of 32 pixels per tile, about 4 yards per pixel)', '(minimap 128, ground texture map 256 instead of 32 pixels per tile, about 4 or 2 yards per pixel)') if k == 'far.ring' else note) for k, v, note in SETTINGS]
    for _w, _id in (('Azeroth', 0), ('Kalimdor', 1)):
        for _sfx in ('', '_r'):
            DATA += [(os.path.join(CM, 'patches', 'groundmap', _w + _sfx + '.dds'), 'cmproxy_far_gmap%d%s.bin' % (_id, _sfx[1:])),
                     (os.path.join(CM, 'patches', 'groundmap', _w + _sfx + '_ring.bin'), 'cmproxy_far_gring%d%s.bin' % (_id, _sfx[1:]))]

# The HD far land (2026-10-16, tools\farheights.py): the .adt heights of whole continents, drawn round the camera in place
# of the .wdl mesh. Only for a source folder that has its shader.
HDLAND = os.path.exists(os.path.join(PROXY, 'shaders', 'hdfar_vs.hlsl'))
if HDLAND:
    SHADERS += [('hdfar_vs.hlsl', 'vs_3_0', 'cmproxy_hdfar_vs.bin')]
    _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'far.hdTest') + 1
    SETTINGS[_at:_at] = [
        ('far.hdLand', '1', 'HD far landscape: 1 = the tiles around the camera with the real heights of the terrain tiles (a height every 4 yards, mesas stay mesas) instead of the coarse far landscape (every 33 yards); 0 = the coarse one as until cm-362'),
        ('far.hdRing', '6', "HD far landscape: this many tiles around the camera's tile (1 to 6; 6 = a good 3 km in every direction)"),
        ('far.hdFull', '2500', 'HD far landscape: up to this many yards at full resolution (a height every 4 yards), beyond that every 8 yards - less = faster')]
    # [far] cover (2026-10-26, the owner's video: Stormwind over the mountains of Elwynn): only for a source folder that has it
    if os.path.exists(os.path.join(PROXY, 'shaders', 'far_depth.hlsli')):
        SHADERS += [('far_ps.hlsl:mainCover', 'ps_3_0', 'cmproxy_far_cover_ps.bin')]
        if HDTILES:
            SHADERS += [('hd_ps.hlsl:mainCover', 'ps_3_0', 'cmproxy_hd_cover_ps.bin')]
        _at = next(i for i, s in enumerate(SETTINGS) if s[0] == 'far.hdFull') + 1
        SETTINGS[_at:_at] = [
            ('far.cover', '1', 'far landscape: 1 = where the game has not loaded its terrain yet (fast flight), the far landscape covers the buildings and trees behind it (otherwise Stormwind stood in front of the mountains before it); 0 = it lies behind everything, as until cm-374'),
            ('far.coverTest', '0', 'for test runs only: 1 = the far landscape in signal colours - red where it covers (no terrain of the game), green where the game has its terrain, blue behind the end of the world')]
    for _w, _id in (('Azeroth', 0), ('Kalimdor', 1)):
        for _src in sorted(glob.glob(os.path.join(CM, 'patches', 'farheights', _w + '_[0-9].bin'))):
            DATA += [(_src, 'cmproxy_far_height%d_%s.bin' % (_id, os.path.basename(_src)[len(_w) + 1:-4]))]

# Comfy Atmosphere's parts built into the proxy (proxy_comfy\, 2026-10-19, the Comfy design notes; GPL-3.0, comfy\): the switches
# the list's keys write and the most asked values, only for a source folder that has them. Every other value of Comfy's keeps
# its default in the code (comfy\config.h) and may be written into cmproxy.ini by hand under the same section.
COMFY = os.path.exists(os.path.join(PROXY, 'comfy_bridge.cpp'))
if COMFY:
    SETTINGS += [
        ('comfy_bridge.stage', '5', 'Comfy Atmosphere in the proxy: how much of it runs (0 = nothing, 1 = sun shadows, 2 = plus volumetric light, 3 = plus sun rays, 4 = plus lamps and darker nights, 5 = plus grass in the wind)'),
        ('comfy_bridge.light', '1', 'Comfy: 1 = volumetric light in the haze (shafts of light, shaded haze is darker); 0 = off, the shadows stay'),
        ('comfy_bridge.night', '1', 'Comfy: 1 = darker nights (moon colour), the lamps stand out more; 0 = the night as in the game'),
        ('comfy_volume.enabled', '1', "Comfy: the sun's shadow map, the base for sun shadows, light and lamps (0 = all of it off)"),
        ('comfy_volume.strength', '20', 'Comfy: strength of the volumetric light (0 to 100)'),
        ('comfy_volume.density', '0.012', 'Comfy: how much light the air scatters (goes with the density of the haze: full at the ground, less above)'),
        ('comfy_sunshadows.enabled', '1', 'Comfy: sun shadows (in rain they withdraw with the sky, the baked ones come back)'),
        ('comfy_sunshadows.world', '1', 'Comfy: 1 = everything casts shadows (buildings, trees, terrain, characters); 0 = only characters, everything fixed keeps the baked shadows'),
        ('comfy_sunshadows.strength', '20', 'Comfy: how dark the shadows of buildings, trees and terrain are (0 to 100)'),
        ('comfy_sunshadows.unitStrength', '45', 'Comfy: how dark the shadows of characters are (0 to 100)'),
        ('comfy_rays.enabled', '1', 'Comfy: sun rays (from the sun in the sky; cloud edges cast none)'),
        ('comfy_rays.strength', '40', 'Comfy: strength of the sun rays (0 to 100)'),
        # cm-370 (the owner, 2026-10-19: "sun, or rather moon rays do not seem to be properly in yet"; runs rays-1..6)
        ('comfy_rays.skyOnly', '0', 'Comfy: 0 = the rays come from the finished sky: sun, moon, gaps in the clouds; 1 = from the sky before our clouds - sun and moon are missing there (their picture comes only afterwards), almost nothing gave rays'),
        ('comfy_rays.maxAngle', '60', 'Comfy: rays show up to this many degrees from the sun or moon (45 to 120; the midday sun stands higher: then only when looking up)'),
        ('comfy_night.strength', '60', 'Comfy: rays and volumetric light at night (the moon), in percent of the day (0 to 100; 25 until cm-369)'),
        ('comfy_lamps.enabled', '1', 'Comfy: lamps, lanterns and torches glow in the air and on the ground'),
        ('comfy_lamps.strength', '26', 'Comfy: strength of the lamps (0 to 100)'),
        ('comfy_lamps.warm', '1', 'Comfy: 1 = every lamp warm (the owner, 2026-10-19); 0 = every lamp in the colour of its model (the street lamps of Tirisfal and Silverpine then glow green) (cm-370)'),
        ('comfy_night.darkness', '0.20', 'Comfy: the world is this much darker in full night (0 to 0.9; with comfy_bridge.night = 1)'),
        ('comfy_grass.enabled', '1', 'Comfy: grass in the wind (the grass moves and gives way to the character)'),
    ]
    if os.path.exists(os.path.join(PROXY, 'shaders', 'far_depth.hlsli')):
        # the same tree's Comfy changes (2026-10-26): lamps at night only, the rays' knee
        _at = next((i for i, x in enumerate(SETTINGS) if x[0] == 'comfy_rays.strength'), None)
        if _at is not None:
            SETTINGS.insert(_at + 1, ('comfy_rays.knee', '0.5', 'Comfy: up to this brightness of the picture (0 to 1) the sun rays are added fully; above it they give way, down to nothing at white - trees, ground and the rays between them as before, the sky around the open sun no longer turns into a white patch; 1 = full everywhere as until cm-374 (2026-10-26)'))
        _at = next((i for i, x in enumerate(SETTINGS) if x[0] == 'comfy_lamps.strength'), None)
        if _at is not None:
            SETTINGS.insert(_at + 1, ('comfy_lamps.day', '0', 'Comfy: how bright lamps glow by day, in percent of the night (0 = only at night; 51 until cm-374). Inside buildings the setting indoors applies'))
    if SUNSOFT:
        # the low sun (2026-10-26, the owner: still a white sky round it): the rays' share on the open sky round the sun
        _at = next((i for i, x in enumerate(SETTINGS) if x[0] == 'comfy_rays.knee'), None)
        if _at is not None:
            SETTINGS[_at + 1:_at + 1] = [
                ('comfy_rays.glare', '0.9', 'Comfy: how much weaker the sun rays are on open sky right at the sun (0 to 1), less farther away, nothing from glareRadius on - there they are no ray but a white blot; over trees, terrain and in the sky farther away as before; 0 = as until cm-375'),
                ('comfy_rays.glareRadius', '0.9', 'Comfy: glare applies up to this far from the sun (in picture heights)'),
                ('comfy_rays.glareLift', '0.3', 'Comfy: the rays take their light from the sky around the sun as if it were this much brighter (at most white) - the sky there is darker now (sky.domeTop, post.glowSun), so the rays over trees and land keep their light; 0 = off')]
    # The candles (2026-10-27, the owner: the Hallow's End candles on the Trade District's fountain "absolutely overloaded") -
    # only for a source folder whose Comfy knows the key.
    _cfg = os.path.join(PROXY, 'comfy', 'config.cpp')
    if os.path.exists(_cfg) and 'L"candles"' in open(_cfg, encoding='utf-8', errors='replace').read():
        _at = next((i for i, x in enumerate(SETTINGS) if x[0] == 'comfy_lamps.warm'), None)
        if _at is not None:
            SETTINGS.insert(_at + 1, ('comfy_lamps.candles', '10', "Comfy: how bright a candle glows, in percent of a lantern - the 33 candles on the fountain in the Trade District (Hallow's End) each glowed like a lantern and became a white blot (2026-10-27); 0 = candles give no light, 100 = as until cm-380"))

# The WoWVanillaRemastered addon in place of the list and its Ctrl+Shift keys (cm-369, the addon's design notes): a source
# folder with addon.rc draws no list, so neither the list's shader nor its [keys] settings go with it. [keys] press, pressNo
# and anywhere stay for the test runs.
ADDON = os.path.exists(os.path.join(PROXY, 'addon.rc'))
if ADDON:
    SHADERS = [s for s in SHADERS if s[2] != 'cmproxy_hud_ps.bin']
    SETTINGS = [s for s in SETTINGS if not s[0].startswith('keys.') or s[0] in ('keys.anywhere', 'keys.press', 'keys.pressNo')]


def build_shaders():
    os.makedirs(os.path.join(PROXY, 'out'), exist_ok=True)
    # the atlases as one file, from before they went in parts: not shipped any more
    for old in glob.glob(os.path.join(PROXY, 'out', 'cmproxy_atlas_[0-9].bin')): os.remove(old)
    for src, out in DATA:
        if not os.path.exists(src): raise SystemExit('missing %s - make it first (py tools\\farcolour.py, py -X utf8 tools\\impplace.py build all)' % src)
        if out in SPLIT:
            f, at, n = SPLIT[out]
            with open(f, 'rb') as h: h.seek(at); data = h.read(n)
            with open(os.path.join(PROXY, 'out', out), 'wb') as h: h.write(data)
            print('%s bytes %d.. -> %s (%d bytes)' % (os.path.basename(src), at, out, len(data)))
            continue
        shutil.copyfile(src, os.path.join(PROXY, 'out', out))
        print('%s -> %s (%d bytes)' % (os.path.basename(src), out, os.path.getsize(src)))
    for src, target, out in SHADERS:
        src, entry = (src.split(':') + ['main'])[:2]      # 'file.hlsl:Entry' for a file with several shaders
        r = subprocess.run([FXC, '/nologo', '/T', target, '/E', entry, '/Fo', os.path.join(PROXY, 'out', out), os.path.join(PROXY, 'shaders', src)],
                           capture_output=True, text=True)
        if r.returncode != 0: raise SystemExit('fxc failed for %s:\n%s%s' % (src, r.stdout, r.stderr))
        print('%s -> %s (%d bytes)' % (src, out, os.path.getsize(os.path.join(PROXY, 'out', out))))


def build():
    r = subprocess.run(['cmd', '/c', os.path.join(PROXY, 'build.bat')], capture_output=True, text=True, cwd=PROXY, encoding='oem', errors='replace')
    lines = (r.stdout + r.stderr).splitlines()       # cmd's message about a missing vswhere.exe takes two lines
    tail = [l for i, l in enumerate(lines) if l.strip() and 'vswhere' not in l and (i == 0 or 'vswhere' not in lines[i - 1])]
    print('\n'.join(tail[-6:]))
    if r.returncode != 0: raise SystemExit('the DLL did not build')
    build_shaders()


def copy(src, dst):
    try:
        shutil.copyfile(src, dst)
    except PermissionError:
        raise SystemExit('%s is in use - close the game first' % dst)


def install(client, pairs, fresh):
    if not os.path.exists(BUILT): raise SystemExit('build the proxy first (py tools\\proxy.py build)')
    for need in ('WoW.exe', 'ssloader.dll'):
        if not os.path.exists(os.path.join(client, need)): raise SystemExit('%s has no %s - not a client this proxy can be loaded into' % (client, need))
    working = os.path.normcase(os.path.abspath(client)) == os.path.normcase(WORKING_COPY)
    if working: build_shaders()
    # the first cut's way in (the proxy as d3d9.dll, DXVK renamed): back to the plain layout
    old, kept = os.path.join(client, 'd3d9.dll'), os.path.join(client, 'dxvk_d3d9.dll')
    if is_proxy(old):
        os.remove(old)
        if os.path.exists(kept): os.rename(kept, old)
        print('the first cut (proxy as d3d9.dll) is gone, DXVK is d3d9.dll again')
    # Everything of the proxy lies in one folder. What a client laid out the old way has next to
    # WoW.exe goes first (that also tells at once whether the game still holds the DLL), its
    # settings move along.
    home = os.path.join(client, FOLDER)
    os.makedirs(home, exist_ok=True)
    gone = 0
    for name in [DLL, 'cmproxy.log'] + [out for src, target, out in SHADERS] + [out for src, out in DATA] + [os.path.basename(p) for p in glob.glob(os.path.join(client, 'cmproxy_*.bin'))]:
        p = os.path.join(client, name)
        if os.path.exists(p):
            try:
                os.remove(p); gone += 1
            except PermissionError:
                raise SystemExit('%s is in use - close the game first' % p)
    ini, was = os.path.join(home, 'cmproxy.ini'), os.path.join(client, 'cmproxy.ini')
    if os.path.exists(was):
        if os.path.exists(ini): print('NOTE: %s is still there next to WoW.exe and is not read any more - the settings in use are %s' % (was, ini))
        else: shutil.move(was, ini); print('the settings (cmproxy.ini) moved into the folder %s' % FOLDER)
    if gone: print('%d files of the old layout next to WoW.exe removed' % gone)
    copy(BUILT, os.path.join(home, DLL))
    for src, target, out in SHADERS:
        copy(os.path.join(PROXY, 'out', out), os.path.join(home, out))
    for src, out in DATA:
        copy(os.path.join(PROXY, 'out', out), os.path.join(home, out))
    # the atlases as one file, from before they went in parts (the proxy would still read them when no parts lie there)
    for old in glob.glob(os.path.join(home, 'cmproxy_atlas_[0-9].bin')):
        try:
            os.remove(old); print('%s (the atlas as one file, now in parts) removed' % os.path.basename(old))
        except PermissionError:
            raise SystemExit('%s is in use - close the game first' % old)
    values = {k: v for k, v, note in SETTINGS}
    if not working and not fresh:
        for k, v in read_ini(ini).items():
            if k in values: values[k] = v
    values['water.ps'] = ','.join(ocean_hashes())
    for p in pairs:
        k, v = p.split('=', 1)
        if '.' not in k: raise SystemExit('want section.key=value, got ' + p)
        values[k] = v
    notes = {k: note for k, v, note in SETTINGS}
    sections = {}
    for k, v in values.items():
        s, key = k.split('.', 1)
        sections.setdefault(s, []).append('%s=%s%s' % (key, v, ('    ; ' + notes[k]) if notes.get(k) else ''))
    with open(ini, 'w', encoding='utf-8') as f:
        f.write('; cmproxy (Client Modding, research state). Saved changes take effect at once; the game may keep running.\n')
        for s in sections: f.write('[%s]\n%s\n' % (s, '\n'.join(sections[s])))
    path, lines, eol = read_dlls(client)
    if not listed(lines) or any(ours(l) and l.strip().lower() == DLL for l in lines):
        lines = [l for l in lines if not ours(l)]
        while lines and not lines[-1].strip(): lines.pop()
        lines.append(LINE)
        write_dlls(path, lines, eol)
    status(client)


def remove(client):
    path, lines, eol = read_dlls(client)
    if any(ours(l) for l in lines): write_dlls(path, [l for l in lines if not ours(l)], eol)
    old, kept = os.path.join(client, 'd3d9.dll'), os.path.join(client, 'dxvk_d3d9.dll')
    if is_proxy(old):
        os.remove(old)
        if os.path.exists(kept): os.rename(kept, old)
    home = os.path.join(client, FOLDER)
    for folder in (home, client):
        for name in [DLL, 'cmproxy.ini', 'cmproxy.log'] + [out for src, target, out in SHADERS]:
            p = os.path.join(folder, name)
            if os.path.exists(p):
                try:
                    os.remove(p)
                except PermissionError:
                    raise SystemExit('%s is in use - close the game first (the line in dlls.txt is already out)' % p)
        for p in glob.glob(os.path.join(folder, 'cmproxy_frame_*.txt')): os.remove(p)
    if os.path.isdir(home) and not os.listdir(home): os.rmdir(home)
    status(client)


def collect(client, run):
    os.makedirs(run, exist_ok=True)
    moved = 0
    home = where(client)
    for p in glob.glob(os.path.join(home, 'cmproxy_frame_*.txt')) + glob.glob(os.path.join(home, 'cmproxy.log')):
        shutil.move(p, os.path.join(run, os.path.basename(p))); moved += 1
    ini = os.path.join(home, 'cmproxy.ini')
    if os.path.exists(ini): shutil.copyfile(ini, os.path.join(run, 'cmproxy.ini'))
    # The sources this run was made with, so that "back to the state of run X" is a copy and not a
    # reconstruction (2026-10-10: the owner asked for exactly that, and it had to be rebuilt by hand).
    src = os.path.join(run, 'src')
    os.makedirs(src, exist_ok=True)
    for f in [os.path.join(PROXY, 'cmproxy.cpp'), os.path.join(HERE, 'proxy.py'), os.path.join(HERE, 'cmdir.py')] + glob.glob(os.path.join(PROXY, 'shaders', '*.hlsl*')):
        shutil.copyfile(f, os.path.join(src, os.path.basename(f)))
    print('moved %d proxy files to %s, sources copied to src' % (moved, run))


# ---- the mod as the launcher carries it ----
# What must never go out with a value from somebody's own file: test pictures, logs, keys pressed
# by a test run, and where the list was dragged to.
BUNDLE_PLAIN = ('post.test', 'log.', 'keys.press', 'keys.pressNo', 'keys.hold', 'keys.listX', 'keys.listY', 'keys.anywhere', 'shade.test', 'rays.test', 'shadow.log',
                'shadow.dump', 'shadow.what', 'air.debug', 'water.debug', 'far.tiles', 'fog.lowTest', 'sky.cloudLod', 'impostor.test', 'test.')


def ini_text(values):
    notes = {k: note for k, v, note in SETTINGS}
    sections = {}
    for k, v in values.items():
        s, key = k.split('.', 1)
        sections.setdefault(s, []).append('%s=%s%s' % (key, v, ('    ; ' + notes[k]) if notes.get(k) else ''))
    text = '; cmproxy (Client Modding, research state). Saved changes take effect at once; the game may keep running.\n'
    for s in sections: text += '[%s]\n%s\n' % (s, '\n'.join(sections[s]))
    return text


def bundle(args):
    """bundle <folder> --version <name> [--profile <cmproxy.ini or a client folder>]: the DLL, its shaders, a settings
    file and manifest.json (name, size, SHA-256 of each) into <folder>, for the launcher's Mods tab
    (launcher/src/main/modules/gfxCore.ts reads it). The settings are this file's defaults; with
    --profile every setting that file has takes its value from there (the owner's own client: what
    he plays with is what the switch gives), except the ones that are tests or logs."""
    import json
    if '--version' not in args or not args or args[0].startswith('--'): raise SystemExit('usage: proxy.py bundle <folder> --version <name> [--profile <cmproxy.ini>]')
    out = os.path.abspath(args[0])
    version = args[args.index('--version') + 1]
    profile = args[args.index('--profile') + 1] if '--profile' in args else None
    if not os.path.exists(BUILT): raise SystemExit('build the proxy first (py tools\\proxy.py build)')
    build_shaders()
    values = {k: v for k, v, note in SETTINGS}
    taken = 0
    if profile:
        if os.path.isdir(profile): profile = os.path.join(where(profile), 'cmproxy.ini')      # a client folder: its settings, wherever they lie
        if not os.path.exists(profile): raise SystemExit('no such file: ' + profile)
        for k, v in read_ini(profile).items():
            if k in values and not k.startswith(BUNDLE_PLAIN) and values[k] != v: values[k] = v; taken += 1
    values['water.ps'] = ','.join(ocean_hashes())
    os.makedirs(out, exist_ok=True)
    for old in glob.glob(os.path.join(out, 'cmproxy*')) + glob.glob(os.path.join(out, 'manifest.json')): os.remove(old)
    names = [DLL] + [o for s, t, o in SHADERS] + [o for s, o in DATA]
    for name in names: shutil.copyfile(os.path.join(PROXY, 'out', name), os.path.join(out, name))
    with open(os.path.join(out, 'cmproxy.ini'), 'w', encoding='utf-8', newline='\r\n') as f: f.write(ini_text(values))
    files = []
    for name in names + ['cmproxy.ini']:
        data = open(os.path.join(out, name), 'rb').read()
        files.append({'name': name, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()})
    serial = serial_of(args, version)
    with open(os.path.join(out, 'manifest.json'), 'w', encoding='utf-8') as f: json.dump({'version': version, 'serial': serial, 'files': files}, f, indent=1)
    print('%s: %d files, %d bytes, version %s (serial %d)%s' % (out, len(files), sum(f['size'] for f in files), version, serial,
                                                   ', %d settings from %s' % (taken, profile) if profile else ''))


def serial_of(args, version):
    """The version's place in the order of versions (the launcher takes what has a higher serial than
    it has): --serial N, else the first number in the version's name (cm-335 -> 335)."""
    import re
    if '--serial' in args: return int(args[args.index('--serial') + 1])
    m = re.search(r'\d+', version)
    if not m: raise SystemExit('the version name %r has no number in it: say --serial <n>' % version)
    return int(m.group(0))


PUBLISHED = os.path.join(os.path.dirname(CM), 'website', 'downloads', 'gfx')


def publish(args):
    r"""publish --version <name> [--serial <n>] [--profile <cmproxy.ini or a client folder>] [--min-launcher <a.b.c>]
    [--to <folder>] [--again]: offers this build to the launchers. The files go into
    website\downloads\gfx\<version>\ (as `bundle` writes them) and current.json there names that
    version: the website backend hands both out (/api/launcher/gfx.json, /gfx/<version>/<file>), and
    a launcher from 1.2.16 on fetches what has a higher serial than the version it has - at its
    start and every half hour - and puts it into the game folder where the mod is switched on.
    So: PUBLISHING IS DEPLOYING to every launcher that talks to this backend. A serial that is not
    higher than the published one is refused (--again: the same serial once more, for a repair)."""
    import json, time
    if '--version' not in args: raise SystemExit('usage: proxy.py publish --version <name> [--serial <n>] [--profile <cmproxy.ini>] [--min-launcher <a.b.c>]')
    version = args[args.index('--version') + 1]
    serial = serial_of(args, version)
    to = os.path.abspath(args[args.index('--to') + 1]) if '--to' in args else PUBLISHED
    current = os.path.join(to, 'current.json')
    if os.path.exists(current):
        now = json.load(open(current, encoding='utf-8'))
        if serial < now.get('serial', 0) or (serial == now.get('serial', 0) and '--again' not in args):
            raise SystemExit('published is %s with serial %s; %s has %d - a launcher takes only a higher serial (--again: the same once more)' % (now.get('version'), now.get('serial'), version, serial))
    out = os.path.join(to, version)
    passed = [out, '--version', version, '--serial', str(serial)]
    if '--profile' in args: passed += ['--profile', args[args.index('--profile') + 1]]
    bundle(passed)
    manifest = json.load(open(os.path.join(out, 'manifest.json'), encoding='utf-8'))
    offer = {'version': version, 'serial': serial, 'published': time.strftime('%Y-%m-%dT%H:%M:%S'), 'files': manifest['files']}
    if '--min-launcher' in args: offer['minLauncher'] = args[args.index('--min-launcher') + 1]
    tmp = current + '.new'
    with open(tmp, 'w', encoding='utf-8') as f: json.dump(offer, f, indent=1)
    # signed (current.json.sig): launchers from 1.4.0 take the offer only with it - it names a DLL the game
    # loads. launcher\scripts\release-sign.mjs, with this PC's key; nothing is published without it.
    signer = os.path.join(os.path.dirname(CM), 'launcher', 'scripts', 'release-sign.mjs')
    r = subprocess.run(['node', signer, 'sign', tmp], capture_output=True, text=True)
    if r.returncode != 0:
        os.remove(tmp)
        raise SystemExit('not published, the offer could not be signed: %s' % (r.stderr or r.stdout).strip())
    os.replace(tmp, current)
    os.replace(tmp + '.sig', current + '.sig')
    print('published: %s (serial %d, %d files, signed) - %s' % (version, serial, len(offer['files']), current))


a = sys.argv[1:]
client = WORKING_COPY
if '--client' in a:
    i = a.index('--client')
    client = os.path.abspath(a[i + 1])
    del a[i:i + 2]
fresh = '--fresh' in a
a = [x for x in a if x != '--fresh']
if not a or a[0] == 'status': status(client)
elif a[0] == 'build': build()
elif a[0] == 'install': install(client, a[1:], fresh)
elif a[0] == 'remove': remove(client)
elif a[0] == 'collect': collect(client, a[1])
elif a[0] == 'bundle': bundle(a[1:])
elif a[0] == 'publish': publish(a[1:])
else: raise SystemExit('usage: proxy.py build | install | remove | status | collect <run> | bundle <folder> --version <name> | publish --version <name>   (see the head of the file)')
