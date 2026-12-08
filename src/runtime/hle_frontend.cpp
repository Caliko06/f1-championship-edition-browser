// Front-end additions written in Lua. The menus are Lua scripts (offline.wad script packs: u32 name hash, u32 size,
// chunk), and the game links the whole Lua 5.0/5.1-work library, parser included, so new behaviour can be added as Lua
// source run in the game's own state instead of patched bytecode:
//  - 0x7521C loads a script by name from the current pack (lua_load 0x58935C with its own reader) and, when asked,
//    runs it (lua_pcall 0x58C1DC at 0x75424). The probe after that call runs kPatch (luaL_loadbuffer 0x5A3CF8 +
//    lua_pcall) with F1CE_CHUNK set to the script's name, so the patch can extend the classes a script defines.
//    Screen scripts are loaded without running (the engine runs them in their own environments); include classes
//    run here. kPatch adds "QUIT GAME" to the navigation bar (see its comments).
//  - os.exit (0x5A9120, never called by the game's scripts) requests the same shutdown as closing the window.
//  - print (luaB_print 0x5A566C) calls a handler the retail game never sets; F1CE_LUA_PRINT=1 logs its arguments.
//  - Lua errors unwind with setjmp/longjmp, which translated code cannot do (see lua_rawrunprotected_hook).
// Things that cost time: the parser allows at most 16 operators in one expression chain ("chunk has too many syntax
// levels"); running Lua can reallocate the thread's stack, so host code keeps stack positions as indices
// (lua_gettop/lua_settop), never as L->top pointers (a stale one corrupted the engine's next push much later).
// F1CE_LUA_PATCH=<file> replaces kPatch (development); F1CE_LUA_LOG=1 logs every script load.
// Hooks and probes in tools/recomp.py.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include "host.h"
#include "kernel.h"
#include "rsx.h"

namespace {
constexpr u32 kToc = 0x70F138;
constexpr u32 kLuaLoadBuffer = 0x5A3CF8, kLuaPcall = 0x58C1DC, kLuaToString = 0x58AB34, kLuaGetTop = 0x588D08,
              kLuaSetTop = 0x588D20, kLuaGC = 0x58949C;

const char kPatch[] = R"LUA(
-- "QUIT GAME" in the bottom bar of the Main Menu only (never in Career/submenus where it could be hit by accident),
-- reached with the pad by moving past the last (or before the first) item, chosen with SELECT: opens the game's
-- native confirmation dialog (gConfirm) before calling os.exit, which the runtime turns into the same shutdown as
-- closing the window. Not over a 3D scene (garage, race pause menus): os.getenv("F1CE_SCENE3D"), nor on the screens
-- that hide the title bar (the 3D driver/team previews).
-- This runs after every script the loader runs, each time with that script's globals table: xmove makes a real
-- global, as NavigationBars.lua does. The game's own tables get no new fields (only wrapped methods); the button's
-- state is F1CEQuit and the objects it keeps are in S.
-- The engine calls the pad handlers unprotected (a Lua error there ends the game), so the button's own logic runs
-- in pcall and falls back to the game's behaviour.
if F1CEQuit == nil then
  local state = {wrapped = setmetatable({}, {__mode = "k"})}
  xmove("F1CEQuit", {focused = false, shown = -1, onMainMenu = false, confirming = false,
                     menuPatched = "", configPatched = "", navPatched = "",
                     state = function() return state end})
end
local Q = F1CEQuit
local S = Q.state()
-- Keep helpers in one table: the game's Lua 5.1-work compiler allows at most 24 locals per function
local H = {}

function H.now()
  return os.time()
end

function H.visible()
  return Q.shown >= 0 and H.now() - Q.shown < 0.3
end

function H.label()
  local lang = game.language()
  local t = {[1] = "SPIEL BEENDEN", [2] = "QUITTER LE JEU", [3] = "ESCI DAL GIOCO", [4] = "SALIR DEL JUEGO",
             [5] = "LOPETA PELI", [10] = "SAIR DO JOGO"}
  return t[lang] or "QUIT GAME"
end

function H.confirmMessage()
  local lang = game.language()
  local t = {
    [1] = "SPIEL WIRKLICH BEENDEN?",
    [2] = "VOULEZ-VOUS VRAIMENT QUITTER LE JEU ?",
    [3] = "SEI SICURO DI VOLER USCIRE DAL GIOCO?",
    [4] = "SEGURO QUE QUIERES SALIR DEL JUEGO?",
    [5] = "HALUATKO VARMASTI LOPETTAA PELIN?",
    [10] = "TEM CERTEZA QUE DESEJA SAIR DO JOGO?",
  }
  return t[lang] or "ARE YOU SURE YOU WANT TO QUIT THE GAME?"
end

-- Offline/MainMenu.lua is the only screen whose menu outcomes start with SinglePlayer and include Extras
function H.isMainMenu(menu)
  if menu == nil or type(menu.mMenuOutcomeItems) ~= "table" then
    return false
  end
  local items = menu.mMenuOutcomeItems
  if items[1] ~= "SinglePlayer" then
    return false
  end
  local i = 2
  while items[i] ~= nil do
    if items[i] == "Extras" then
      return true
    end
    i = i + 1
  end
  return false
end

function H.confirmOpen()
  if Q.confirming then
    return true
  end
  return gConfirm ~= nil and gConfirm.blockOutcome == false
end

function H.canShowQuit()
  if os.getenv("F1CE_WEB") then
    return false
  end
  if not Q.onMainMenu or S.mainMenu == nil then
    return false
  end
  if S.mainMenu.mOutcomeSent == true or H.confirmOpen() then
    return false
  end
  return true
end

function H.isProfileMenu(menu)
  if menu == nil or type(menu.mMenuOutcomeItems) ~= "table" then
    return false
  end
  local items = menu.mMenuOutcomeItems
  return items[1] == "LoadProfile" and items[2] == "CreateProfile"
end

function H.selectable(menu, i)
  local item = menu.mMenuObjects[i]
  return item ~= nil and item.mState ~= nil and item.mState < 2
end

-- true when no selectable item lies beyond the current one in direction dir
function H.atEnd(menu, dir)
  local i = menu.mCurrentMenuItem + dir
  while i >= 1 and i <= menu.mMenuItemCount do
    if H.selectable(menu, i) then
      return false
    end
    i = i + dir
  end
  return true
end

function H.setArrows(menu, on)
  local arrows = menu.mSelectionArrow
  if arrows == nil then
    return
  end
  if on then
    if S.arrowsWere ~= nil then
      arrows.mActive = S.arrowsWere
    end
    S.arrowsWere = nil
  else
    S.arrowsWere = arrows.mActive
    arrows.mActive = false
  end
end

function H.unfocus()
  if Q.focused and S.menu ~= nil then
    H.setArrows(S.menu, true)
  end
  Q.focused = false
  S.menu = nil
  S.env = nil
end

function H.report(err)
  print("F1CE: Quit Game error: " .. tostring(err))
end

function H.restoreFocus()
  local menu = S.menu
  H.unfocus()
  if menu ~= nil and menu.mMenuObjects ~= nil then
    local cur = menu.mMenuObjects[menu.mCurrentMenuItem]
    if cur ~= nil and cur.mState == 0 then
      cur:setState(1)
    end
  end
end

function H.onConfirmQuit(result)
  Q.confirming = false
  if result == 1 then
    print("F1CE: Quit Game confirmed")
    os.exit()
  else
    print("F1CE: Quit Game cancelled")
    graph.pop()
  end
end

function H.quit()
  sfx.play(sfx.select)
  print("F1CE: Quit Game selected")
  H.restoreFocus()
  if gConfirm ~= nil and gConfirm.start ~= nil and localised ~= nil then
    Q.confirming = true
    local ok, err = pcall(function()
      local yesText = localised.string("MSC_YES")
      local noText = localised.string("MSC_NO")
      gConfirm.start(H.confirmMessage(), H.onConfirmQuit, yesText, noText, true)
    end)
    if ok then
      return
    end
    Q.confirming = false
    H.report(err)
  end
  os.exit()
end

-- the screen's own onSelect may act on the current item without calling Menu:userSelect (Quick Race and Grand Prix
-- Weekend, PreRace.lua: START RACE): take SELECT first. The screen is found on the call stack (its onMenuUp/onMenuDown
-- called Menu:moveSelection): the environment whose Menu is the menu moved, else the first one with an onSelect (a
-- level further up can be another screen's: wrapping that one left SELECT to the screen); returns the screen's env
function H.findScreen(menu)
  local first
  for level = 1, 12 do
    local ok, env = pcall(getfenv, level)
    if ok and type(env) == "table" and env ~= _G and type(rawget(env, "onSelect")) == "function" then
      if rawget(env, "Menu") == menu then
        return env
      end
      first = first or env
    end
  end
  return first
end

function H.hookScreen(env)
  if env == nil then
    return nil
  end
  local onSelect = rawget(env, "onSelect")
  if S.wrapped[env] ~= onSelect then
    local wrapped = function(state)
      if state == 1 and Q.focused and S.env == env and H.visible() and H.canShowQuit() then
        H.quit()
        return
      end
      return onSelect(state)
    end
    rawset(env, "onSelect", wrapped)
    S.wrapped[env] = wrapped
  end
  return env
end

-- tools/qa.mjs (F1CE_LUA_LOG): every menu shown or moved prints "[qa] menu <outcomes>@<current>", a choice
-- "[qa] select <current>", so the bot walks menus by name (mMenuOutcomeItems: SinglePlayer, Extras, ...)
H.qa = os.getenv("F1CE_LUA_LOG") ~= nil or os.getenv("F1CE_AUTO_MODE") ~= nil
function H.qaMenu(menu, what)
  if not H.qa then
    return
  end
  pcall(function()
    local items, names, objs = menu.mMenuOutcomeItems, {}, menu.mMenuObjects
    for i = 1, menu.mMenuItemCount or 0 do
      local o = type(objs) == "table" and objs[i] or nil
      local label = type(o) == "table" and (o.mText or o.mLabel or o.mName or o.mTitle or o.mString) or nil
      names[i] = type(items) == "table" and items[i] ~= nil and tostring(items[i]) or label ~= nil and tostring(label) or tostring(i)
      if label == nil and type(o) == "table" and not S.qaKeys then   -- once: what an unnamed item carries
        S.qaKeys = true
        local k = {}
        for key, v in pairs(o) do table.insert(k, tostring(key) .. ":" .. type(v)) end
        print("[qa] keys " .. table.concat(k, " "))
      end
    end
    local cur = menu.mCurrentMenuItem or 0
    print("[qa] " .. what .. " " .. table.concat(names, "|") .. "@" .. (names[cur] or tostring(cur)))
  end)
end

-- Served content: F1CE_SERVED lists the calendar tracks whose files the host can open (hle_quickrace.cpp
-- served_tracks). With fewer than the 18 races, every row that needs another track is removed: the championship and
-- Career run the whole calendar, F1TV and its replays any track, and the circuit list keeps the served ones only.
-- A track that is not served would otherwise load forever (fs open: tracks/<t>/<t>.tbf -> not in the served set).
H.served, H.servedCount = {}, 0
do
  local s, at = F1CE_SERVED or "", 1
  while true do
    local a, b = string.find(s, "%d+", at)
    if a == nil then break end
    H.served[tonumber(string.sub(s, a, b))] = true
    H.servedCount = H.servedCount + 1
    at = b + 1
  end
end
H.partial = H.servedCount > 0 and H.servedCount < 18
H.hidden = H.partial and {WorldChampionship = true, Career = true, F1TV = true} or {}
H.rows = {"mMenuTextItems", "mMenuOutcomeItems", "mHelpText", "mMenuItemHighlighed", "mMenuCallbackItems"}
-- The attract demo (30 s idle on the Main Menu) picks its circuit in GridGenerator.lua: game.track(math.random(18)) when
-- game.gamemode() is mode_demonstration. An unserved pick (indy, 2026-12-05) sat on LOADING forever; that one draw now
-- lands on the next served circuit, so the demo stays random over the served ones. (Not game.track itself: the engine
-- calls that field as a native function, and a Lua wrapper there crashed the boot, indirect call to 00000000.)
if H.partial and not S.demoRandomWrapped then
  S.demoRandomWrapped = true
  local random = math.random
  math.random = function(a, b)
    if b == nil and a == 18 and game.gamemode() == game.mode_demonstration then
      local v, n = random(18), 0
      while not H.served[v] and n < 18 do
        v, n = math.mod(v, 18) + 1, n + 1
      end
      return v
    end
    if a == nil then
      return random()
    elseif b == nil then
      return random(a)
    end
    return random(a, b)
  end
end


-- The menu scripts are loaded once with run 0 (frontend: script ... loaded (status 0, run 0)), so this patch never runs
-- after them: the cut happens when a menu activates, in the class wrappers (patchLifecycle).
-- a script's own menu (Offline/SinglePlayerSimulation.lua): its rows are parallel lists, cut at the same index
function H.trimRows(m)
  local out = rawget(m, "mMenuOutcomeItems")
  if type(out) ~= "table" then
    return
  end
  for i = table.getn(out), 1, -1 do
    if H.hidden[out[i]] then
      for _, k in ipairs(H.rows) do
        if type(rawget(m, k)) == "table" then
          table.remove(m[k], i)
        end
      end
    end
  end
end

-- the circuit list (Offline/CircuitSelect.lua): the engine steps the selector's value by one track and hands it to
-- mTrackSelect.setGetFunction(v) (-> game.track(v)); onItemIncrease then reads game.track() back for the label and the
-- flyover. The setter skips to the next served track in the direction of the step, and the screen starts on one.
function H.trimTracks(m)
  local sel = m.mTrackSelect
  local set = sel.setGetFunction
  if set ~= nil and not S.wrapped[set] then
    local guard = function(v)
      if v == nil then
        return set()
      end
      local cur, n = game.track(), 0
      local dir = (v == cur + 1 or v < cur - 1) and 1 or -1
      while not H.served[v] and n < 20 do
        v, n = v + dir, n + 1
        if v > 18 then
          v = 1
        elseif v < 1 then
          v = 18
        end
      end
      return set(v)
    end
    S.wrapped[guard] = true
    sel.setGetFunction = guard
  end
  if not H.served[game.track()] then
    local first = 1
    while not H.served[first] and first < 18 do
      first = first + 1
    end
    game.track(first)
    m.mNewTrack = first
    m.mCurrentTrack = first
  end
  if H.qa then
    print("[qa] tracks " .. (F1CE_SERVED or "") .. " current " .. tostring(game.track()))
  end
end

-- before a menu activates: cut its rows, and skip hidden rows that Offline/Extras.lua adds at activation with
-- addMenuItem(self, i, text, outcome, help, cb)
function H.servedOnly(m)
  if not H.partial then
    return
  end
  H.trimRows(m)
  local out = rawget(m, "mMenuOutcomeItems")
  if type(out) == "table" and type(m.mMenuItemCount) == "number" and m.mMenuItemCount > table.getn(out) then
    m.mMenuItemCount = table.getn(out)
  end
  local add = rawget(m, "addMenuItem")
  if add ~= nil and not S.wrapped[add] then
    local cut = function(self, i, text, outcome, help, cb)
      if H.hidden[outcome] then
        return i
      end
      return add(self, i, text, outcome, help, cb)
    end
    S.wrapped[cut] = true
    rawset(m, "addMenuItem", cut)
  end
end

-- after it activated: the circuit list is filled by customActivate
function H.servedAfter(m)
  if H.partial and rawget(m, "mTrackSelect") ~= nil then
    local ok, err = pcall(H.trimTracks, m)
    if not ok then
      H.report(err)
    end
  end
end


function H.patchLifecycle(cls, isTextMenu)
  -- onActivate / onDeactivate live on ClassMenu (via __index), not directly on cls, so read without rawget
  local onActivate = cls.onActivate
  if onActivate ~= nil then
    cls.onActivate = function(self)
      H.unfocus()
      if isTextMenu and H.isMainMenu(self) then
        Q.onMainMenu = true
        S.bootDone = true
        S.bootLoadingProfile = nil
        S.mainMenu = self
        S.autoPractice = nil
        S.mp = nil
        if S.paddockPracticeActive then
          S.paddockPracticeActive = false
          os.getenv("F1CE_PRACTICE_STOP")
        end
        os.getenv("F1CE_ROOMS_FETCH")
        os.getenv("F1CE_TRACK_WARM")
        pcall(H.hookMainMenuSelect, self)
      else
        Q.onMainMenu = false
        S.mainMenu = nil
      end
      if isTextMenu and S.mp and H.isMpMenu(self) then
        pcall(H.mpFill, self)
      end
      if isTextMenu and S.bp and S.bp.menu == self and S.bp.refilling then
        pcall(H.bpFill, self)
      elseif isTextMenu and H.isProfileMenu(self) and os.getenv("F1CE_WEB") and not os.getenv("F1CE_NO_SEED") then
        pcall(H.bpOpen, self)
      end
      pcall(H.servedOnly, self)
      if S.autoPractice == nil and S.mpPractice == nil and not S.bootLoadingProfile then
        os.getenv("F1CE_RACE_HANDOFF_END")
      end
      local r = onActivate(self)
      H.servedAfter(self)
      H.qaMenu(self, "menu")
      pcall(H.stepAutoPractice, self)
      return r
    end
  end
  local reactivate = cls.ReActivateMenu
  if reactivate ~= nil then
    cls.ReActivateMenu = function(self)
      H.unfocus()
      if isTextMenu and H.isMainMenu(self) then
        Q.onMainMenu = true
        S.bootDone = true
        S.bootLoadingProfile = nil
        S.mainMenu = self
        S.autoPractice = nil
        S.mp = nil
        if S.paddockPracticeActive then
          S.paddockPracticeActive = false
          os.getenv("F1CE_PRACTICE_STOP")
        end
        os.getenv("F1CE_ROOMS_FETCH")
        os.getenv("F1CE_TRACK_WARM")
        pcall(H.hookMainMenuSelect, self)
      else
        Q.onMainMenu = false
        S.mainMenu = nil
      end
      if isTextMenu and S.mp and H.isMpMenu(self) then
        pcall(H.mpFill, self)
      end
      pcall(H.servedOnly, self)
      if S.autoPractice == nil and S.mpPractice == nil then
        os.getenv("F1CE_RACE_HANDOFF_END")
      end
      local r = reactivate(self)
      H.qaMenu(self, "menu")
      return r
    end
  end
  local onDeactivate = cls.onDeactivate
  if onDeactivate ~= nil then
    cls.onDeactivate = function(self)
      if S.bp and S.bp.menu == self and not S.bp.refilling then
        S.bp = nil
      end
      if S.mp and S.mp.menu == self and not S.mp.refilling then
        pcall(H.mpClose, self)
      end
      if isTextMenu and (S.mainMenu == self or H.isMainMenu(self)) then
        Q.onMainMenu = false
        S.mainMenu = nil
        H.unfocus()
      end
      return onDeactivate(self)
    end
  end
end

-- Up/Down in a menu: true when the move was the button's (focus taken), false to let the menu move
function H.quitMove(self, dir)
  if Q.focused and (S.menu ~= self or not H.visible() or not H.canShowQuit()) then
    H.unfocus()
  end
  if not H.canShowQuit() or not H.isMainMenu(self) then
    return false
  end
  if dir == 0 or self.mMenuObjects == nil or self.mOutcomeSent == true then
    return false
  end
  if Q.focused then
    -- leave the button. The current item is still the one the button was taken from, its enlarged font and position
    -- untouched: on in the same direction is the menu's own move (it wraps to the other end), back re-highlights it
    -- without a move. updateItemHighlight shifts the current and previous items by relative offsets (MainMenu's
    -- enlarged font), so a move from any other item would leave labels displaced, more on every round trip.
    local back = (dir > 0) ~= (S.dir > 0)
    H.unfocus()
    if not back then
      return false
    end
    local cur = self.mMenuObjects[self.mCurrentMenuItem]
    if cur ~= nil and cur.mState == 0 then
      cur:setState(1)
    end
    self.mPreviousMenuItem = self.mCurrentMenuItem
    sfx.play(sfx.move)
    return true
  end
  if not H.visible() or not H.atEnd(self, dir) then
    return false
  end
  local cur = self.mMenuObjects[self.mCurrentMenuItem]
  if cur ~= nil and cur.mState == 1 then
    cur:setState(0)
  end
  -- as a real move does (screens animate from the previous item to the current one: MainMenu's picture)
  self.mPreviousMenuItem = self.mCurrentMenuItem
  Q.focused = true
  S.menu = self
  S.dir = dir
  H.setArrows(self, false)
  sfx.play(sfx.move)
  S.env = H.hookScreen(H.findScreen(self))
  return true
end

function H.patchMenu(cls, isTextMenu)
  local moveSelection = cls.moveSelection
  cls.moveSelection = function(self, dir)
    local ok, handled = pcall(H.quitMove, self, dir)
    if not ok then
      H.report(handled)
    elseif handled then
      return
    end
    local r = moveSelection(self, dir)
    H.qaMenu(self, "menu")
    return r
  end
  local userSelect = cls.userSelect
  if userSelect ~= nil then
    cls.userSelect = function(self)
      if S.mp and S.mp.menu == self then
        pcall(H.mpSelect, self)
        return
      end
      if S.bp and S.bp.menu == self then
        local ok, handled = pcall(H.bpSelect, self)
        if ok and handled then
          return
        end
      end
      if Q.focused and S.menu == self and H.visible() and H.canShowQuit() then
        H.quit()
        return
      end
      if S.autoGarageMenu == self then
        S.autoGarageMenu = nil
        os.getenv("F1CE_PAD_MACRO:clear")
        if S.autoPractice == nil then
          os.getenv("F1CE_RACE_HANDOFF_END")
        end
      end
      H.qaMenu(self, "select")
      return userSelect(self)
    end
  end
  -- config menus: left/right would change the row that was highlighted before the button took the focus
  local changeValue = rawget(cls, "changeValueOfSelection")
  if changeValue ~= nil then
    rawset(cls, "changeValueOfSelection", function(self, a, b)
      if Q.focused and S.menu == self then
        return
      end
      return changeValue(self, a, b)
    end)
  end
  -- track active menu so Quit Game only appears on the Main Menu
  H.patchLifecycle(cls, isTextMenu)
end

function H.drawArrow(sprite, x, y, w, h, mirrored)
  local d = gDimensionDefs
  sprite:rectangle(x, y, w, h)
  if mirrored then
    sprite:sts(d.SelectionArrowWST, d.MinST, -d.SelectionArrowWST, d.SelectionArrowHST)
  else
    sprite:sts(d.MinST, d.MinST, d.SelectionArrowWST, d.SelectionArrowHST)
  end
  sprite:draw()
end

-- made on the first draw, in the navigation bar's own callback (the game makes its pens and sprites in its scripts)
function H.makeResources()
  S.pen = pen(gFonts.Small)
  S.pen:scalex(1)
  S.pen:alignv(pen.alignbottom)
  S.pen:alignh(pen.aligncentre)
  S.pen:subpixels(true)
  S.pos = point(0, 0)
  S.text = H.label()
  S.arrowTexture = texture("Frontend/Textures/Selection_Arrows_half.pct")
  S.arrowTexture:wrapu(texture.clamp)
  S.arrowTexture:wrapv(texture.clamp)
  S.arrows = {sprite(), sprite(), sprite(), sprite()}
  local red = colour(255, 0, 0, 255)
  S.arrows[1]:texture(S.arrowTexture)
  S.arrows[2]:texture(S.arrowTexture)
  S.arrows[3]:texture(S.arrowTexture)
  S.arrows[4]:texture(S.arrowTexture)
  S.arrows[1]:colour(red)
  S.arrows[2]:colour(red)
  S.arrows[3]:colour(red)
  S.arrows[4]:colour(red)
end

function H.drawQuit(nb)
  Q.shown = H.now()
  if S.pen == nil then
    H.makeResources()
  end
  local d = gDimensionDefs
  local cx = d.screenWidth / 2
  local y = gLayoutDefs.okButY + d.navigationButtonOffsetY
  S.pos.x = cx
  S.pos.y = y
  S.penShadow.DrawShadow(S.text, nb.mTextColour, nb.mShadowColour, S.pen, S.pos)
  S.pen:position(S.pos)
  S.pen:colour(nb.mTextColour)
  S.pen:draw(S.text)
  if Q.focused then
    local w = d.selectionArrowWidth
    local h = d.selectionArrowHeight
    -- (y grows upwards: a rectangle's y is its bottom edge; centred on the capitals, as the menu's arrows)
    local half = S.pen:width(S.text) / 2
    local bottom = y + S.pen:height(gFonts.LetterAUniCode) / 2 - h / 2
    local step = w * 0.55
    local gap = 4
    H.drawArrow(S.arrows[1], cx - half - gap - w - step, bottom, w, h, false)
    H.drawArrow(S.arrows[2], cx - half - gap - w, bottom, w, h, false)
    H.drawArrow(S.arrows[3], cx + half + gap, bottom, w, h, true)
    H.drawArrow(S.arrows[4], cx + half + gap + step, bottom, w, h, true)
  end
end

function H.patchNavigation(env)
  local nb = rawget(env, "NavigationButtons")
  if nb == nil or Q.navPatched == tostring(nb) then
    return
  end
  Q.navPatched = tostring(nb)
  S.penShadow = rawget(env, "PenShadow")
  local onRender = nb.onRender
  nb.onRender = function(self)
    onRender(self)
    if S.mp then
      pcall(H.mpFrame)
    end
    if S.mpPractice then
      pcall(H.mpPracticeStep)
    end
    -- (the 3D preview screens, driver and team select, trophies, unlocks, hide the title and draw too little for
    -- F1CE_SCENE3D)
    local o = gNavBarOverride
    if H.canShowQuit() and o.mShowNavButtons and o.mShowTitle ~= false then
      if self.mButtons ~= nil and not S.broken and not os.getenv("F1CE_SCENE3D") then
        local ok, err = pcall(H.drawQuit, self)
        if not ok then
          S.broken = true
          H.report(err)
        end
      end
    end
    if Q.onMainMenu and not H.confirmOpen() and o.mShowNavButtons and o.mShowTitle ~= false then
      if self.mButtons ~= nil and not os.getenv("F1CE_SCENE3D") and os.getenv("F1CE_WEB") then
        pcall(H.drawMainMenuLobby, self)
      end
    end
  end
  print("F1CE: Quit Game added to the navigation bar (Main Menu only)")
end

-- "Unlock all classic cars and Jerez" (launcher: F1CE_UNLOCK_ALL). The menus ask game.reward_classiccar(n) (the
-- unlockable classic cars, n = 1..4: team select, pre-race, garage, Records) and game.reward_circuit(1) (Jerez:
-- circuit select, pre-race) whether a reward was earned; the answer is bits of the game state (+0x244 / +0x248,
-- 0x1FBEE8 / 0x1FBD60) set by the reward screens. Only the question is answered here, nothing is written: the
-- profile keeps its real progress and the reward screens still come when a reward is won. reward_circuit(2) is
-- asked too (pre-race) and has no track behind it.
-- game is a userdata whose functions are the fields of its metatable: they are replaced there (storing a field in
-- game itself faults in the engine, outside Lua's error handling).
function H.unlockAll()
  if not os.getenv("F1CE_UNLOCK_ALL") or type(getmetatable(game)) ~= "table" then
    return
  end
  if F1CEUnlockAll == nil then
    xmove("F1CEUnlockAll", {})
  end
  local U = F1CEUnlockAll
  local mt = getmetatable(game)
  local reward = rawget(mt, "reward_classiccar")
  if reward ~= nil and reward ~= U.classic then
    U.classic = function(n, set)
      if set == nil then
        return true
      end
      return reward(n, set)
    end
    rawset(mt, "reward_classiccar", U.classic)
    print("F1CE: classic cars unlocked")
  end
  local rewardCircuit = rawget(mt, "reward_circuit")
  if rewardCircuit ~= nil and rewardCircuit ~= U.circuit then
    U.circuit = function(n, set)
      if set == nil and n == 1 then
        return true
      end
      return rewardCircuit(n, set)
    end
    rawset(mt, "reward_circuit", U.circuit)
    print("F1CE: Jerez unlocked")
  end
end

-- Auto-map physical PC keyboard whenever F1CE's VirtualKeyBoard (vKeyboardMgr) activates/deactivates:
-- letters/digits/Space/Backspace/Delete/Enter/Escape go straight to cellKbRead, and Backspace/Delete never fire Back.
function H.patchKeyboard(kb)
  local mgr = kb or vKeyboardMgr
  if mgr == nil or Q.kbPatched == tostring(mgr) then
    return
  end
  local t = type(mgr) == "table" and mgr or getmetatable(mgr)
  if type(t) ~= "table" then
    return
  end
  local origAct = rawget(t, "onActivate")
  if type(origAct) ~= "function" then
    return
  end
  Q.kbPatched = tostring(mgr)
  rawset(t, "onActivate", function()
    os.getenv("F1CE_KB_ON")
    return origAct()
  end)
  local origDeact = rawget(t, "onDeactivate")
  if type(origDeact) == "function" then
    rawset(t, "onDeactivate", function()
      os.getenv("F1CE_KB_OFF")
      return origDeact()
    end)
  end
  print("F1CE: vKeyboardMgr auto-mapped to physical PC keyboard")
end

-- Native in-game Online Paddock (Grand Prix rooms, Free Practice live ghosts, and 5 real BCES00005 profiles)
-- rendered with F1 CE's own fonts, PenShadow, Selection_Arrows_half.pct and sfx inside the Main Menu.
H.tracks = {
  {id = "bahrain",     label = "BAHRAIN",     cal = 1},
  {id = "melbourne",   label = "MELBOURNE",   cal = 3},
  {id = "monaco",      label = "MONACO",      cal = 7},
  {id = "silverstone", label = "SILVERSTONE", cal = 8},
  {id = "canada",      label = "CANADA",      cal = 9},
  {id = "monza",       label = "MONZA",       cal = 15},
  {id = "suzuka",      label = "SUZUKA",      cal = 17},
  {id = "brazil",      label = "INTERLAGOS",  cal = 18},
}
function H.trackCal(id)
  for i = 1, table.getn(H.tracks) do
    if H.tracks[i].id == id then return H.tracks[i].cal end
  end
  return 8
end
function H.stepAutoPractice(m)
  if m == nil then return end
  local items, objs = m.mMenuOutcomeItems, m.mMenuObjects
  local o = type(objs) == "table" and objs[1] or nil
  local lbl = type(o) == "table" and (o.mText or o.mLabel or o.mName or o.mTitle or o.mString) or nil
  local i1 = type(items) == "table" and items[1] ~= nil and tostring(items[1]) or (lbl ~= nil and tostring(lbl) or nil)
  if i1 == "MEN_TTR_LG" and os.getenv("F1CE_PRACTICE_GARAGE") then
    S.autoGarageMenu = m
    os.getenv("F1CE_RACE_HANDOFF")
    os.getenv("F1CE_PAD_MACRO:leave_garage")
    print("[qa] practice_auto LeaveGarage")
    return
  end
  local ap = S.autoPractice
  if ap == nil then return end
  local i2 = type(items) == "table" and items[2] ~= nil and tostring(items[2]) or nil
  if i1 == "InstantRace" and i2 == "TestDrive" and not ap.didSp then
    ap.didSp = true
    S.autoGarageMenu = m
    game.track(ap.track)
    os.getenv("F1CE_PAD_MACRO:down_cross")
    print("[qa] practice_auto TestDrive track=" .. tostring(ap.track))
  elseif (i1 == "MEN_COM_SR" or i1 == "Start") and not ap.didStart then
    ap.didStart = true
    S.autoGarageMenu = m
    game.track(ap.track)
    S.autoPractice = nil
    os.getenv("F1CE_PRACTICE_ARM")
    os.getenv("F1CE_PAD_MACRO:cross")
    print("[qa] practice_auto Start track=" .. tostring(ap.track))
  end
end
H.profiles = {
  {dir = "BCES00005455146632P000", drv = "falonso",     tag = "ALO", label = "FERNANDO ALONSO  -  RENAULT"},
  {dir = "BCES00005455146632P001", drv = "mschumacher", tag = "MSC", label = "MICHAEL SCHUMACHER  -  FERRARI"},
  {dir = "BCES00005455146632P002", drv = "kraikkonen",  tag = "RAI", label = "KIMI RAIKKONEN  -  MCLAREN"},
  {dir = "BCES00005455146632P003", drv = "jbutton",     tag = "BUT", label = "JENSON BUTTON  -  HONDA"},
  {dir = "BCES00005455146632P004", drv = "mwebber",     tag = "WEB", label = "MARK WEBBER  -  WILLIAMS"},
}

function H.parseRooms()
  os.getenv("F1CE_ROOMS_SYNC")
  local raw = F1CE_ROOMS_RAW or ""
  if S.roomsRaw == raw and S.roomsParsed ~= nil then
    return S.roomsParsed
  end
  local out = {}
  local pos = 1
  while pos <= string.len(raw) do
    local nl = string.find(raw, "\n", pos, true)
    local line = nl and string.sub(raw, pos, nl - 1) or string.sub(raw, pos)
    pos = nl and (nl + 1) or (string.len(raw) + 1)
    if string.len(line) > 0 and line ~= "READY" then
      local p = {}
      local at = 1
      while at <= string.len(line) do
        local bar = string.find(line, "|", at, true)
        table.insert(p, bar and string.sub(line, at, bar - 1) or string.sub(line, at))
        at = bar and (bar + 1) or (string.len(line) + 1)
      end
      if p[1] and p[2] and p[5] then
        local ph = p[7] or ""
        table.insert(out, {kind = p[1], track = p[2], players = tonumber(p[3]) or 0, max = tonumber(p[4]) or 11, id = p[5], pending = (p[6] == "1"), phase = ph, inRace = (ph == "racing")})
      end
    end
  end
  S.roomsRaw = raw
  S.roomsParsed = out
  return out
end

-- Boot profile menu (LoadProfile|CreateProfile|DeleteProfile): the web build has no save list (overlay::save_list is
-- UNAVAILABLE, so native LoadProfile loads F1CE_PROFILE silently), so LoadProfile opens a second page of the same
-- menu with the 5 seeded profiles as its rows (the Extras trick of H.mp*): choosing one remembers it
-- (F1CE_SET_PROFILE -> host::select_profile) and runs the native LoadProfile. S.bp.page: home (native rows) / list.
function H.bpOpen(m)
  local function copy(t)
    local o = {}
    for k, v in pairs(t or {}) do o[k] = v end
    return o
  end
  S.bp = {menu = m, page = "home", title0 = m.mMenuTitle or false,
          text = copy(m.mMenuTextItems), out = copy(m.mMenuOutcomeItems), help = copy(m.mHelpText),
          cb = copy(m.mMenuCallbackItems)}
  S.bp.n = table.getn(S.bp.out)
  pcall(H.bpHookBack, m)
end

function H.bpLists(m, text, out, help, cb, n)
  m.mMenuTextItems, m.mMenuOutcomeItems, m.mHelpText, m.mMenuCallbackItems = text, out, help, cb
  if type(m.mMenuItemCount) == "number" then
    m.mMenuItemCount = n
  end
end

function H.bpHome(m)
  local P = S.bp
  local function copy(t)
    local o = {}
    for k, v in pairs(t) do o[k] = v end
    return o
  end
  H.bpLists(m, copy(P.text), copy(P.out), copy(P.help), copy(P.cb), P.n)
  m.mMenuTitle = P.title0 or nil
end

-- rows for the page about to be built by onActivate
function H.bpFill(m)
  local P = S.bp
  if P.page == "home" then
    H.bpHome(m)
    return
  end
  P.rows = H.bpProfiles()
  local text, out, help = {}, {}, {}
  for i = 1, table.getn(P.rows) do
    local pr = P.rows[i]
    text[i], out[i] = pr.label, pr.dir
    help[i] = P.page == "delete" and "DELETE THIS PROFILE" or "LOAD THIS PROFILE"
  end
  -- no profile on disk (all deleted, or the seed fetch failed): a 0-row page leaves mMenuObjects nil and the game's own
  -- ProfileManagerMenu code indexes it (unprotected Lua error, the game exits), so one row says so; picking it goes home
  if table.getn(P.rows) == 0 then
    text[1], out[1], help[1] = "NO DRIVER PROFILES", "NoProfiles", "CREATE A PROFILE FIRST"
  end
  m.mMenuTitle = P.page == "delete" and "DELETE DRIVER PROFILE" or "SELECT DRIVER PROFILE"
  H.bpLists(m, text, out, help, {}, table.getn(text))
end

-- the profiles on disk (hle_savedata.cpp savedata_profiles), seeded ones first with their driver, then the player's
function H.bpProfiles()
  F1CE_PROFILES_RAW = nil
  os.getenv("F1CE_PROFILES_SYNC")
  local raw, seen, rows, extra = F1CE_PROFILES_RAW or "", {}, {}, {}
  local pos = 1
  while pos <= string.len(raw) do
    local nl = string.find(raw, "\n", pos, true)
    local line = nl and string.sub(raw, pos, nl - 1) or string.sub(raw, pos)
    pos = nl and (nl + 1) or (string.len(raw) + 1)
    local b1 = string.find(line, "|", 1, true)
    local b2 = b1 and string.find(line, "|", b1 + 1, true)
    if b1 and b2 then
      local dir, sub = string.sub(line, 1, b1 - 1), string.sub(line, b2 + 1)
      seen[dir] = true
      if string.find(dir, "P%d%d%d$") then
        table.insert(extra, {dir = dir, drv = "", tag = "", label = (sub ~= "" and string.upper(sub) or dir)})
      end
    end
  end
  for i = 1, table.getn(H.profiles) do
    local pr = H.profiles[i]
    if seen[pr.dir] then table.insert(rows, pr) end
  end
  for i = 1, table.getn(extra) do
    local known = false
    for j = 1, table.getn(H.profiles) do
      if H.profiles[j].dir == extra[i].dir then known = true end
    end
    if not known then table.insert(rows, extra[i]) end
  end
  return rows
end

function H.bpRefill(m, page, item)
  local P = S.bp
  P.page = page
  P.refilling = true
  local ok, err = pcall(function()
    m:onDeactivate()
    m.mCurrentMenuItem = item or 1
    m:onActivate()
    m.mCurrentMenuItem = item or 1
  end)
  P.refilling = false
  if not ok then
    H.report(err)
  end
end

function H.bpHookBack(m)
  local env = type(m.customActivate) == "function" and getfenv(m.customActivate) or nil
  if env == nil or type(env.onBack) ~= "function" or S.wrapped[env.onBack] then
    return
  end
  local orig = env.onBack
  local wrapped = function(a, b, c)
    local P = S.bp
    if a == 1 and P ~= nil and P.menu ~= nil and not P.refilling and P.page ~= "home" then
      if P.menu.mOutcomeSent == false then
        sfx.play(sfx.back)
        H.bpRefill(P.menu, "home")
      end
      return
    end
    return orig(a, b, c)
  end
  S.wrapped[wrapped] = true
  env.onBack = wrapped
end

-- true when the select was ours (home > LoadProfile opens the list); a list pick returns false after the native
-- rows are rebuilt (LoadProfile highlighted), so the menu's own select goes on
function H.bpSelect(m)
  local P = S.bp
  if P.refilling or m.mOutcomeSent == true then
    return true
  end
  if P.page == "home" then
    local o = P.out[m.mCurrentMenuItem]
    if o == "CreateProfile" then
      os.getenv("F1CE_PROFILE_CREATE")   -- the game's create saves into a free directory (hle_savedata.cpp g_create)
      return false
    end
    if o ~= "LoadProfile" and o ~= "DeleteProfile" then
      return false
    end
    sfx.play(sfx.select)
    H.bpRefill(m, o == "DeleteProfile" and "delete" or "list")
    return true
  end
  local pr = P.rows and P.rows[m.mCurrentMenuItem]
  if pr == nil then
    sfx.play(sfx.back)
    H.bpRefill(m, "home")
    return true
  end
  local outcome = "LoadProfile"
  if P.page == "delete" then
    outcome = "DeleteProfile"
    os.getenv("F1CE_DELETE_PROFILE:" .. pr.dir)   -- cellSaveDataDelete removes this one (no PS3 save list)
    print("[qa] profile_delete " .. pr.dir)
  else
    os.getenv("F1CE_SET_PROFILE:" .. pr.dir .. ":" .. pr.drv .. ":" .. pr.tag)
    print("[qa] profile_pick " .. pr.dir)
  end
  local item = 1
  for i = 1, P.n do
    if P.out[i] == outcome then item = i end
  end
  H.bpRefill(m, "home", item)   -- the rows' own outcomes are rebuilt (userSelect sends the highlighted object's)
  return false
end

function H.drawMainMenuLobby(nb)
  local rooms = H.parseRooms()
  local r = rooms[1]
  if r == nil then return end
  if S.pen == nil then H.makeResources() end
  if S.mainLobbyCol == nil then S.mainLobbyCol = colour(255, 92, 82, 255) end
  local d = gDimensionDefs
  local cx = d.screenWidth / 2
  local y = gLayoutDefs.okButY + d.navigationButtonOffsetY
  local tag = r.inRace and " [IN RACE]" or (r.pending and " [OPENING]" or "")
  local msg
  if r.kind == "gp" then
    msg = "LIVE LOBBY LOCKED: GP " .. string.upper(r.track) .. " (" .. r.players .. "/" .. r.max .. ")" .. tag .. "  -  MULTIPLAYER"
  else
    msg = "LIVE LOBBY LOCKED: PRACTICE " .. string.upper(r.track) .. " (" .. r.players .. " ONLINE)" .. tag .. "  -  MULTIPLAYER"
  end
  S.pos.x = cx
  S.pos.y = y
  S.penShadow.DrawShadow(msg, S.mainLobbyCol, nb.mShadowColour, S.pen, S.pos)
  S.pen:position(S.pos)
  S.pen:colour(S.mainLobbyCol)
  S.pen:draw(msg)
end

-- Multiplayer: the game's own Extras screen (Offline/Extras.lua), its rows replaced. Main Menu > MULTIPLAYER sends the
-- Extras outcome (native zoom), and while S.mp is set the rows, title and help are ours: customActivate fills the
-- parallel lists, then calls onActivate, which the wrapper in patchLifecycle reaches first (H.mpFill). The pages are
-- S.mp.page: home (FREE PRACTICE ONLINE / GRAND PRIX ONLINE, or the live lobby to join), prac / gp (the circuits).
function H.isMpMenu(m)
  if S.mp.menu == m then
    return true
  end
  local out = rawget(m, "mMenuOutcomeItems")
  if type(out) == "table" and out[1] == "LearningTips" and S.mp.menu == nil then
    S.mp.menu = m
    return true
  end
  return false
end

function H.mpItems()
  local P = S.mp
  local items = {}
  local rooms = H.parseRooms()
  local r = rooms[1]
  P.sig = r ~= nil and (r.kind .. r.track .. r.id .. r.players .. tostring(r.pending) .. (r.phase or "")) or ""
  if r ~= nil and P.page ~= "home" then
    P.page = "home"
  end
  if P.launching then
    table.insert(items, {label = "LOCKING LOBBY...", out = "mpWait", help = "LOCKING SESSION ON SERVER..."})
    return items
  end
  if P.page == "home" then
    if r ~= nil then
      local help = r.inRace and "RACE IN PROGRESS - SELECT TO QUEUE FOR NEXT LOBBY" or (r.pending and "LOBBY LOCKED (OPENING) - JOIN TO PLAY" or "LOBBY LOCKED (LIVE) - JOIN TO PLAY")
      local tag = r.inRace and " [IN RACE]" or (r.pending and " [OPENING]" or "")
      if r.kind == "gp" then
        local lbl = r.inRace and ("QUEUE NEXT GP: " .. string.upper(r.track) .. " (" .. r.players .. "/" .. r.max .. ")" .. tag)
                    or ("JOIN LIVE GP: " .. string.upper(r.track) .. " (" .. r.players .. "/" .. r.max .. ")" .. tag)
        table.insert(items, {label = lbl,
                             out = "mpLive", help = help, action = "launch", spec = "gp:" .. r.track .. ":" .. r.id .. ":join:0"})
      else
        table.insert(items, {label = "JOIN LIVE PRACTICE: " .. string.upper(r.track) .. " (" .. r.players .. " ONLINE)" .. tag,
                             out = "mpLive", help = help, action = "launch", spec = "prac:" .. r.track, cal = H.trackCal(r.track)})
      end
    else
      local help = "NO ACTIVE LOBBY - CREATE SESSION"
      table.insert(items, {label = "FREE PRACTICE ONLINE", out = "mpPrac", help = help, action = "page", page = "prac"})
      table.insert(items, {label = "GRAND PRIX ONLINE", out = "mpGP", help = help, action = "page", page = "gp"})
    end
  else
    for i = 1, table.getn(H.tracks) do
      local t = H.tracks[i]
      if not H.partial or H.served[t.cal] then
        local spec = P.page == "gp" and ("gp:" .. t.id .. ":gp-lobby:host:" .. tostring(t.cal)) or ("prac:" .. t.id)
        table.insert(items, {label = t.label, out = "mpT" .. i, help = "SELECT CIRCUIT TO OPEN LOBBY", action = "launch",
                             spec = spec, cal = P.page == "prac" and t.cal or nil})
      end
    end
  end
  return items
end

-- the screen's back: a circuit page returns to home (rows refilled), home falls through to the native Back outcome
function H.mpHookBack(m)
  local env = type(m.customActivate) == "function" and getfenv(m.customActivate) or nil
  if env == nil or type(env.onBack) ~= "function" or S.wrapped[env.onBack] then
    return
  end
  local orig = env.onBack
  local wrapped = function(a, b, c)
    local P = S.mp
    if a == 1 and P ~= nil and P.menu ~= nil and not P.refilling and (P.page ~= "home" or P.launching) then
      if P.menu.mOutcomeSent == false then
        sfx.play(sfx.back)
        P.page = "home"
        P.launching = false
        H.mpRefill(P.menu)
      end
      return
    end
    return orig(a, b, c)
  end
  S.wrapped[wrapped] = true
  S.mpBackOrig = orig
  env.onBack = wrapped
end

function H.mpFill(m)
  local P = S.mp
  P.menu = m
  if P.title0 == nil then
    P.title0 = m.mMenuTitle or false
  end
  m.mMenuTitle = "MULTIPLAYER"
  local items = H.mpItems()
  P.items = items
  m.mMenuTextItems, m.mMenuOutcomeItems, m.mHelpText, m.mMenuCallbackItems = {}, {}, {}, {}
  for i = 1, table.getn(items) do
    m.mMenuTextItems[i] = items[i].label
    m.mMenuOutcomeItems[i] = items[i].out
    m.mHelpText[i] = items[i].help
  end
  if type(m.mMenuItemCount) == "number" then
    m.mMenuItemCount = table.getn(items)
  end
  pcall(H.mpHookBack, m)
end

function H.mpRefill(m)
  local P = S.mp
  P.refilling = true
  local ok, err = pcall(function()
    m:onDeactivate()
    m.mCurrentMenuItem = 1
    m:onActivate()
  end)
  P.refilling = false
  if not ok then
    H.report(err)
  end
end

function H.mpClose(m)
  if S.mp.title0 ~= nil then
    m.mMenuTitle = S.mp.title0 or nil
  end
  S.mp = nil
end

function H.mpOpen(menu)
  S.mp = {page = "home", lastFetch = H.now()}
  H.unfocus()
  sfx.play(sfx.select)
  os.getenv("F1CE_ROOMS_FETCH")
  menu:customOutcome("Extras")
  gMenuImage.mScaling = true
  pcall(menu.resetAttract, menu)
  print("[qa] multiplayer open")
end

function H.mpSelect(m)
  local P = S.mp
  local it = P.items ~= nil and P.items[m.mCurrentMenuItem] or nil
  if it == nil or P.refilling or m.mOutcomeSent == true then
    return
  end
  if it.action == "page" then
    P.page = it.page
    -- only Grand Prix Online reloads into the online image: warm it (wasm, ONLINE.BIN, its lobby reads) here, not on
    -- opening the screen, where it cost ~258 MB even for players who go to Free Practice (that runs in this image)
    if it.page == "gp" then
      os.getenv("F1CE_ONLINE_WARM")
    end
    H.mpRefill(m)
  elseif it.action == "launch" then
    P.launching = true
    P.launchAt = H.now()
    os.getenv("F1CE_LAUNCH:" .. it.spec)
    H.mpRefill(m)
  end
end

-- every frame (navigation bar): lobby polling, the practice launch, and the rows following the live lobby
function H.mpFrame()
  local P = S.mp
  local m = P.menu
  if m == nil or P.refilling or m.mOutcomeSent == true then
    return
  end
  -- the Extras screen starts its own movie after a delay: not behind this one
  m.mMovieFading = true
  if os.getenv("F1CE_PRACTICE_LAUNCH") then
    local cal = F1CE_PRACTICE_CAL or 0
    P.launching = false
    if cal > 0 then
      -- Free Practice runs from the Main Menu's Single Player: accelerate transitions now, then H.mpPracticeStep drives it
      S.mpPractice = {track = cal, t = 0}
      os.getenv("F1CE_RACE_HANDOFF")
      pcall(S.mpBackOrig, 1)
      return
    end
    os.getenv("F1CE_ROOMS_FETCH")
    H.mpRefill(m)
    return
  end
  if P.launching and H.now() - (P.launchAt or 0) > 8 then
    P.launching = false
    H.mpRefill(m)
    return
  end
  if H.now() - P.lastFetch >= 10 then
    P.lastFetch = H.now()
    os.getenv("F1CE_ROOMS_FETCH")
  end
  if not P.launching then
    local rooms = H.parseRooms()
    local r = rooms[1]
    local sig = r ~= nil and (r.kind .. r.track .. r.id .. r.players .. tostring(r.pending) .. (r.phase or "")) or ""
    if sig ~= P.sig then
      H.mpRefill(m)
    end
  end
end

-- on the Main Menu again with a Free Practice pending: pick Single Player; H.stepAutoPractice takes it from there
function H.mpPracticeStep()
  local pr = S.mpPractice
  local m = S.mainMenu
  if m == nil or not Q.onMainMenu or m.mOutcomeSent == true or not graph.is_top() then
    pr.t = 0
    return
  end
  pr.t = pr.t + 1
  if pr.t < 15 then
    return
  end
  S.mpPractice = nil
  S.paddockPracticeActive = true
  S.autoPractice = {track = pr.track}
  os.getenv("F1CE_RACE_HANDOFF")
  m.mCurrentMenuItem = 1
  m:userSelect()
  print("[qa] practice_auto start track=" .. tostring(pr.track))
end

function H.hookMainMenuSelect(menu)
  local env = (menu ~= nil and type(menu.customActivate) == "function" and getfenv(menu.customActivate)) or _G
  if env == nil or type(env.onSelect) ~= "function" or Q.mpPatched == tostring(env.onSelect) then
    return
  end
  local origOnSelect = env.onSelect
  env.onSelect = function(a, b, c)
    if a == 1 and S.mpPractice ~= nil then
      S.mpPractice = nil
    end
    if a == 1 and menu ~= nil and menu.getCurrentMenuItem ~= nil then
      local ok, idx = pcall(function() return menu:getCurrentMenuItem() end)
      if ok and idx == 2 and menu.mMenuOutcomeItems ~= nil and menu.mMenuOutcomeItems[idx] == "MultiPlayer" then
        if menu.mOutcomeSent == false and graph.is_top() then
          pcall(H.mpOpen, menu)
        end
        return
      end
    end
    return origOnSelect(a, b, c)
  end
  Q.mpPatched = tostring(env.onSelect)
  print("F1CE: MainMenu MultiPlayer opens the Extras screen as Multiplayer")
end

-- Every race start is a graph outcome: the PreRace form's Start (Quick Race, Time Trial, Race Weekend, Championship),
-- the attract demo's TVMode. Sending one tells the host to run the game clock faster until the track file opens
-- (frontend_handoff_begin), so the fade, the gap and the white screen before the Loading screen are short. Both ways a
-- script sends one are wrapped: graph.outcome(name) and the menu classes' customOutcome(self, name), each passed exactly
-- its own arguments (the start screen sends DoStartScreen every frame until the graph takes it). A menu that
-- activates before the track file opens ends it (F1CE_RACE_HANDOFF_END): that Start led to a menu (Career's form opens
-- the career screens), not to a race.
H.raceOutcomes = {Start = true, StartTestDriveWithGhost = true, TVMode = true}
function H.outcomeSent(name)
  if H.qa and S.lastOutcome ~= name then
    S.lastOutcome = name
    print("[qa] outcome " .. tostring(name) .. " mode " .. tostring(game.gamemode()))
  end
  if name == "LeaveGarage" then
    os.getenv("F1CE_RACE_HANDOFF_END")
  elseif H.raceOutcomes[name] or (not S.bootDone and (name == "Continue" or name == "LoadProfile" or name == "success")) then
    if name == "LoadProfile" then S.bootLoadingProfile = true end
    os.getenv("F1CE_RACE_HANDOFF")
  end
end

function H.wrapOutcome(t, key)
  local f = t[key]
  if type(f) ~= "function" or rawget(t, "F1CE_" .. key) ~= nil then
    return
  end
  rawset(t, "F1CE_" .. key, f)
  if key == "outcome" then
    rawset(t, key, function(a) pcall(H.outcomeSent, a) return f(a) end)
  else
    rawset(t, key, function(a, b) pcall(H.outcomeSent, b) return f(a, b) end)
  end
end

function H.patchMenuBg(mm)
  local m = mm or gMenuMovie
  if m ~= nil and type(m) == "table" and Q.bgPatched ~= tostring(m) then
    local origTrans = m.onTransition
    if type(origTrans) == "function" then
      Q.bgPatched = tostring(m)
      m.onTransition = function(t)
        origTrans(t)
        if m.mWhiteSprite ~= nil then
          local a = math.floor((1.0 - (t or 0)) * 255)
          if a < 0 then a = 0 elseif a > 255 then a = 255 end
          pcall(function() m.mWhiteSprite:colour(212, 218, 227, a) end)
        end
      end
      if m.mWhiteSprite ~= nil then
        pcall(function() m.mWhiteSprite:colour(212, 218, 227, 255) end)
      end
      print("F1CE: metallic-slate F1 menu tint installed")
    end
  end
end

function H.apply(tm, cm, kb, mm)
  H.unlockAll()
  if tm ~= nil and Q.menuPatched ~= tostring(tm) then
    Q.menuPatched = tostring(tm)
    H.patchMenu(tm, true)
    print("F1CE: Quit Game added to the text menus (Main Menu only)")
  end
  -- the config menus (options: toggles and sliders) inherit from ClassMenu, not from gClassTextMenu
  if cm ~= nil and Q.configPatched ~= tostring(cm) then
    Q.configPatched = tostring(cm)
    H.patchMenu(cm, false)
    print("F1CE: Quit Game config menu guard installed")
  end
  if tm ~= nil then
    H.patchNavigation(getfenv(tm.updateItemHighlight))
  end
  pcall(H.patchKeyboard, kb)
  pcall(H.patchMenuBg, mm)
  pcall(H.wrapOutcome, graph, "outcome")
  pcall(H.wrapOutcome, tm, "customOutcome")
  pcall(H.wrapOutcome, cm, "customOutcome")
end
xmove("F1CEApply", H.apply)
H.apply(gClassTextMenu, gClassConfigMenu, vKeyboardMgr, gMenuMovie)
)LUA";

const bool g_log = getenv("F1CE_LUA_LOG") != nullptr;
const bool g_auto_mode = getenv("F1CE_AUTO_MODE") != nullptr;
const bool g_print = [] {
    const char* e = getenv("F1CE_LUA_PRINT");
    return e && *e && *e != '0';
}();

std::string compact_lua(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    while (i < src.size()) {
        size_t nl = src.find('\n', i);
        if (nl == std::string::npos) nl = src.size();
        size_t first = i;
        while (first < nl && (src[first] == ' ' || src[first] == '\t' || src[first] == '\r')) ++first;
        // Strip blank lines and full-line `--` comments (kPatch has no multiline string literals).
        if (first < nl && !(src[first] == '-' && first + 1 < nl && src[first + 1] == '-')) {
            out.append(src, first, nl - first);
            out.push_back('\n');
        }
        i = nl + 1;
    }
    return out;
}

std::string patch_source() {
    if (const char* path = getenv("F1CE_LUA_PATCH")) {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            std::stringstream ss;
            ss << f.rdbuf();
            LOG_I("frontend: Lua patch from %s", path);
            return ss.str();
        }
        LOG_W("F1CE_LUA_PATCH: cannot read %s", path);
    }
    return compact_lua(kPatch);
}

// Calls guest code at addr (not an OPD) and leaves the caller's registers as they were.
u64 call_code(PPUContext& c, u32 addr, std::initializer_list<u64> args) {
    const PPUContext saved = c;
    int i = 0;
    for (u64 a : args) c.r[3 + i++] = a;
    c.r[2] = kToc;
    call_indirect(c, addr);
    const u64 r = c.r[3];
    c = saved;
    return r;
}

u32 guest_string(const std::string& s) {
    const u32 ea = mem::alloc((u32)s.size() + 1);   // HLE heap: always inside guest memory
    memcpy(gmem(ea), s.data(), s.size());
    st8(ea + (u32)s.size(), 0);
    return ea;
}

std::string chunk_name(PPUContext& c) {
    // 0x7521C keeps its name argument (u32 length, u32 string, also the chunk name given to lua_load) at r1 + 280
    const u32 len = ld32((u32)c.r[1] + 280), name = ld32((u32)c.r[1] + 284);
    return name ? gstr(name, len < 256 ? len : 256) : std::string();
}

// Runs src in state L: compile errors and runtime errors are logged and leave the stack as it was.
void run_lua(PPUContext& c, u32 L, const std::string& src, const char* what) {
    static u32 name_ea = guest_string("=f1ce_frontend");
    static u32 buf = 0, cap = 0;   // the HLE heap has no free: one buffer, grown when needed
    if (src.size() + 1 > cap) {
        cap = (u32)src.size() + 1024;
        buf = mem::alloc(cap);
    }
    memcpy(gmem(buf), src.data(), src.size());
    st8(buf + (u32)src.size(), 0);
    // (by index: running the patch can reallocate the thread's stack, so a saved L->top would point into the old one)
    const u64 top = call_code(c, kLuaGetTop, {L});
    u64 status = call_code(c, kLuaLoadBuffer, {L, buf, src.size(), name_ea});
    if (status == 0) status = call_code(c, kLuaPcall, {L, 0, 0, 0});
    if (status != 0) {
        const u32 msg = (u32)call_code(c, kLuaToString, {L, (u64)(s64)-1});
        LOG_W("frontend: Lua patch failed after %s (%llu): %s", what, (unsigned long long)status,
              msg ? gstr(msg, 1024).c_str() : "?");
    }
    call_code(c, kLuaSetTop, {L, top});
}
}  // namespace

// The Loading screen fades for a fixed 2.0 s at both ends: 0x24FE6C (Stop_Loading, clone 0x250200) loops frames
// for D seconds after the data is ready, 0x24FD00 fades it in over D. D is one .data float (0x10009C80, read only by
// those loops) that the game never changes, so the screen outlasted the load by ~1.7 s. F1CE_LOAD_FADE=<seconds> sets
// it (default 0.3; 2 = retail). hle_boot.cpp zeroes it for the skipped intro and restores 2.0 at the first attract():
// this runs at every script load, so it takes the restored value over then and never touches the zero.
void shorten_loading_fade() {
    constexpr u32 kFadeSeconds = 0x10009C80;
    static bool logged = false;
    if (ld32(kFadeSeconds) != 0x40000000) return;                              // not the retail 2.0f (or the boot's 0)
    if (ld32(0x24FE6C) != 0x7C2C0B78 || ld32(0x24FE70) != 0x7C0802A6) return;   // not the EBOOT's Stop_Loading loop
    float s = 0.15f;
    if (const char* e = getenv("F1CE_LOAD_FADE")) s = (float)atof(e);
    if (!(s >= 0.0f && s < 2.0f)) return;
    u32 bits;
    memcpy(&bits, &s, 4);
    st32(kFadeSeconds, bits);
    if (!logged) {
        logged = true;
        LOG_I("frontend: loading screen fade %.2f s (retail 2.00)", s);
    }
}

// START RACE -> the Loading screen: the front-end graph plays the pre-race menu's fade, a 1.5 s gap and the white
// screen's fade (all native node durations in the graph data: 0.52 + 1.5 + 0.5 s, no disc read until the track file
// opens), 2.5 to 2.8 s of nothing to wait for. From START RACE until the track's first file opens the game clock the
// guest reads (sys_time_get_system_time) runs F1CE_HANDOFF_SPEED times faster (default 6), so those screens end sooner
// with the same fades, and it stays continuous: the offset gained is kept, never taken back.
namespace {
std::atomic<bool> g_handoff{false};
std::atomic<u64> g_handoff_start{0}, g_handoff_off{0};   // real us of the signal; offset (us) gained before it
std::atomic<u64> g_race_outcome{0};                       // real us of the race outcome, until its track file opens
constexpr u64 kHandoffCapUs = 5000000;                    // real time: covers multi-menu auto-practice & online boot chains
double handoff_speed() {
    static const double v = [] {
        const char* e = getenv("F1CE_HANDOFF_SPEED");
        const double x = e ? atof(e) : 6.0;
        return x >= 1.0 && x <= 20.0 ? x : 6.0;
    }();
    return v;
}
}  // namespace

static std::mutex g_clock_mtx;

u64 frontend_clock_us(u64 us) {
    if (!g_handoff.load(std::memory_order_acquire))
        return us + g_handoff_off.load(std::memory_order_relaxed);
    std::lock_guard lk(g_clock_mtx);
    if (!g_handoff.load(std::memory_order_relaxed))
        return us + g_handoff_off.load(std::memory_order_relaxed);
    const u64 t0 = g_handoff_start.load(std::memory_order_relaxed);
    const u64 base = g_handoff_off.load(std::memory_order_relaxed);
    const u64 w = us > t0 ? us - t0 : 0;
    if (w >= kHandoffCapUs) {
        // the window ran its whole length (no track file opened): update offset BEFORE clearing g_handoff under lock
        const u64 next_off = base + (u64)((handoff_speed() - 1.0) * kHandoffCapUs);
        g_handoff_off.store(next_off, std::memory_order_relaxed);
        g_handoff.store(false, std::memory_order_release);
        LOG_I("frontend: race start fast clock closed by its time cap");
        return us + next_off;
    }
    return us + base + (u64)((handoff_speed() - 1.0) * w);
}

void frontend_handoff_begin() {
    u64 none = 0;
    g_race_outcome.compare_exchange_strong(none, time_usec());
    if (handoff_speed() <= 1.0) return;
    std::lock_guard lk(g_clock_mtx);
    if (g_handoff.load(std::memory_order_relaxed)) return;
    g_handoff_start.store(time_usec(), std::memory_order_relaxed);
    g_handoff.store(true, std::memory_order_release);
    LOG_I("frontend: race start fast clock x%.1f", handoff_speed());
}

// a menu activated: the outcome led to another screen, not to a track; close keeping the offset (monotonic clock)
void frontend_handoff_end() {
    g_race_outcome.store(0);
    std::lock_guard lk(g_clock_mtx);
    if (!g_handoff.load(std::memory_order_relaxed)) return;
    const u64 t0 = g_handoff_start.load(std::memory_order_relaxed);
    const u64 base = g_handoff_off.load(std::memory_order_relaxed);
    const u64 now = time_usec();
    const u64 w = std::min<u64>(now > t0 ? now - t0 : 0, kHandoffCapUs);
    g_handoff_off.store(base + (u64)((handoff_speed() - 1.0) * w), std::memory_order_relaxed);
    g_handoff.store(false, std::memory_order_release);
    LOG_I("frontend: race start fast clock closed by a menu after %.2f s", w / 1e6);
}

void frontend_file_opened(const std::string& path) {
    if (path.find("/tracks/") == std::string::npos || path.find(".tbf") == std::string::npos) return;
    // the window, measured: console, so a QA log has it with page time
    if (const u64 o = g_race_outcome.exchange(0))
        printf("[perf] race start: track file %.2f s after the race outcome (fast clock x%.1f)\n",
               (time_usec() - o) / 1e6, handoff_speed());
    else
        printf("[perf] race start: track file open, no race outcome before it\n");
    std::lock_guard lk(g_clock_mtx);
    if (!g_handoff.load(std::memory_order_relaxed)) return;
    const u64 t0 = g_handoff_start.load(std::memory_order_relaxed);
    const u64 base = g_handoff_off.load(std::memory_order_relaxed);
    const u64 now = time_usec();
    const u64 w = std::min<u64>(now > t0 ? now - t0 : 0, kHandoffCapUs);
    g_handoff_off.store(base + (u64)((handoff_speed() - 1.0) * w), std::memory_order_relaxed);
    g_handoff.store(false, std::memory_order_release);
    LOG_I("frontend: race start fast clock closed at the track file after %.2f s (+%.2f s of game clock)",
          w / 1e6, (handoff_speed() - 1.0) * w / 1e6);
}

// probe at 0x7534C: lua_load of a script returned (r3 status, r26 run it, r27 = lua_State)
void lua_script_loaded(PPUContext& c) {
    shorten_loading_fade();
    const int status = (int)c.r[3];
    const u32 L = (u32)c.r[27];
    const u64 kb = L ? call_code(c, kLuaGC, {L, 3, 0}) : 0;
    if (g_log) {
        LOG_I("frontend: script %s loaded (status %d, run %d, lua_gc=%llu KB)",
              chunk_name(c).c_str(), status, (int)c.r[26], (unsigned long long)kb);
    }
    if (L) {
        if (status == 4) {
            LOG_E("frontend: lua_load OOM on %s (lua_gc=%llu KB)", chunk_name(c).c_str(), (unsigned long long)kb);
            call_code(c, kLuaGC, {L, 2, 0});
        } else if (status == 0 && kb >= 560) {
            call_code(c, kLuaGC, {L, 2, 0});
        }
    }
}

std::string served_tracks();   // hle_quickrace.cpp
void quick_race_warm_arm();      // hle_quickrace.cpp: the Main Menu showed, track warm hints start

// probe at 0x75428: a script loaded by 0x7521C has run (r27 = lua_State)
void lua_script_ran(PPUContext& c) {
    static const std::string patch = patch_source();
    if (patch.find_first_not_of(" \r\n") == std::string::npos) return;
    const u32 L = (u32)c.r[27];
    static const std::string served = "F1CE_SERVED = \"" + served_tracks() + "\"\n";
    if (!getenv("F1CE_LUA_PATCH")) {
        static const char kProbe[] =
            "if F1CEApply then F1CEApply(gClassTextMenu,gClassConfigMenu,vKeyboardMgr,gMenuMovie) return 'ok' end return 'init'";
        static u32 probe_name_ea = guest_string("=f1ce_probe");
        static u32 probe_ea = guest_string(kProbe);
        constexpr u64 kProbeLen = sizeof(kProbe) - 1;
        auto run_probe = [&](std::string& out) -> u64 {
            const u64 top = call_code(c, kLuaGetTop, {L});
            u64 st = call_code(c, kLuaLoadBuffer, {L, probe_ea, kProbeLen, probe_name_ea});
            if (st == 0) st = call_code(c, kLuaPcall, {L, 0, 1, 0});
            if (st == 0) {
                const u32 r_ea = (u32)call_code(c, kLuaToString, {L, (u64)(s64)-1});
                if (r_ea) out = gstr(r_ea, 16);
            }
            call_code(c, kLuaSetTop, {L, top});
            return st;
        };
        std::string probe_res;
        u64 st = run_probe(probe_res);
        if (st != 0) {
            call_code(c, kLuaGC, {L, 2, 0});
            probe_res.clear();
            st = run_probe(probe_res);
        }
        if (st == 0 && probe_res == "ok") {
            if (call_code(c, kLuaGC, {L, 3, 0}) >= 480) call_code(c, kLuaGC, {L, 2, 0});
            return;
        }
        if (call_code(c, kLuaGC, {L, 3, 0}) >= 384) call_code(c, kLuaGC, {L, 2, 0});
    }
    const std::string name = chunk_name(c);
    std::string esc;
    for (char ch : name) {
        if (ch == '\\' || ch == '"') esc += '\\';
        esc += ch;
    }
    run_lua(c, L, "F1CE_CHUNK = \"" + esc + "\"\n" + served + patch, name.c_str());
    call_code(c, kLuaGC, {L, 2, 0});
}

// Lua errors unwind with the guest's setjmp/longjmp (0x668C54/0x668D78), which translated code cannot do: longjmp
// would return to its caller. The game's scripts never raise an error, but a protected call has to work for the
// patch (and makes script errors survivable), so the two ends of Lua's error handling run on host exceptions.
namespace {
struct LuaError { u32 jmp; };
}
// 0x58DE18 luaD_rawrunprotected(L, f, ud): runs f(L, ud) with a struct lua_longjmp (previous +0, jmp_buf +4,
// status +548) linked at L + 80; returns its status
bool lua_rawrunprotected_hook(PPUContext& c) {
    const PPUContext entry = c;
    const u32 L = (u32)c.r[3], f = (u32)c.r[4], sp = (u32)c.r[1] - 0x2A0, lj = sp + 0x70;
    st64(sp, c.r[1]);   // the frame the original allocates (back chain)
    st32(lj, ld32(L + 80));
    st32(lj + 548, 0);
    st32(L + 80, lj);
    c.r[1] = sp;
    c.r[3] = L;
    c.r[4] = entry.r[5];
    c.r[2] = ld32(f + 4);
    try {
        call_indirect(c, ld32(f));
    } catch (const LuaError& e) {
        if (e.jmp != lj) throw;
    }
    const u32 status = ld32(lj + 548);
    c = entry;
    st32(L + 80, ld32(lj));
    c.r[3] = (u64)(s64)(s32)status;
    return true;
}
// 0x58DDA4 luaD_throw(L, errcode)
bool lua_throw_hook(PPUContext& c) {
    const u32 jmp = ld32((u32)c.r[3] + 80);
    if (!jmp) {   // unprotected: the original calls the panic function and exits
        const u32 msg = (u32)call_code(c, kLuaToString, {c.r[3], (u64)(s64)-1});
        const std::string err = msg ? gstr(msg, 1024) : "?";
        LOG_E("frontend: unprotected Lua error, the game exits: %s", err.c_str());
        std::printf("FATAL: unprotected Lua error: %s\n", err.c_str());
        std::fflush(stdout);
        return false;
    }
    st32(jmp + 548, (u32)c.r[4]);
    throw LuaError{jmp};
}

// 0x5A9120 os.exit
bool lua_os_exit_hook(PPUContext& c) {
    LOG_I("frontend: Quit Game");
    host::request_quit();
    c.r[3] = 0;
    return true;
}

// 0x5A8EF0 os.getenv (never called by the game's scripts): os.getenv("F1CE_SCENE3D") is true while the frame shown
// is a 3D scene (garage, race, pause menus: >= 800 draws), where the patch keeps the button away;
// os.getenv("F1CE_UNLOCK_ALL") is the launcher option
bool lua_os_getenv_hook(PPUContext& c) {
    static const bool unlock_all = [] {
        const char* e = getenv("F1CE_UNLOCK_ALL");
        return e && *e && *e != '0';
    }();
    const u32 L = (u32)c.r[3];
    const u32 s = (u32)call_code(c, kLuaToString, {L, 1});
    if (!s) return false;
    const std::string name = gstr(s, 512);
    bool value;
    static bool g_practice_arm_garage = false;
    if (name == "F1CE_SCENE3D") value = rsx::g_last_frame_draws >= 800;
    else if (name == "F1CE_WEB") {
#ifdef F1CE_HOST_WEB
        value = true;
#else
        value = false;
#endif
    } else if (name == "F1CE_NO_SEED") {
        const char* e = getenv("F1CE_NO_SEED");
        value = e && *e && *e != '0';
    } else if (name == "F1CE_UNLOCK_ALL") value = unlock_all;
    else if (name == "F1CE_RACE_HANDOFF") { frontend_handoff_begin(); value = true; }
    else if (name == "F1CE_RACE_HANDOFF_END") { frontend_handoff_end(); value = true; }
    else if (name == "F1CE_KB_ON") { host::kb_set_typing(true); value = true; }
    else if (name == "F1CE_KB_OFF") { host::kb_set_typing(false); value = false; }
    else if (name == "F1CE_OPEN_LOBBY") { host::open_lobby(); value = true; }
    else if (name == "F1CE_ROOMS_FETCH") { host::rooms_refresh(); value = true; }
    else if (name == "F1CE_ONLINE_WARM") { host::online_warm(); value = true; }
    else if (name == "F1CE_TRACK_WARM") { quick_race_warm_arm(); value = true; }
    else if (name == "F1CE_ROOMS_SYNC") {
        static u32 s_last_gen = 0;
        static u32 s_last_L = 0;
        const u32 gen = host::rooms_gen();
        if (gen != s_last_gen || L != s_last_L) {
            s_last_gen = gen;
            s_last_L = L;
            std::string raw = host::rooms_data();
            std::string esc;
            esc.reserve(raw.size() + 16);
            for (char ch : raw) {
                if (ch == '\\' || ch == '"') { esc += '\\'; esc += ch; }
                else if (ch == '\n') esc += "\\n";
                else if (ch != '\r') esc += ch;
            }
            run_lua(c, L, "xmove(\"F1CE_ROOMS_RAW\", \"" + esc + "\")", "rooms_sync");
        }
        value = true;
    } else if (name == "F1CE_PRACTICE_LAUNCH") {
        const int cal = host::take_practice_launch_cal();
        if (cal != 0) {
            run_lua(c, L, "xmove(\"F1CE_PRACTICE_CAL\", " + std::to_string(cal) + ")", "practice_cal");
            value = true;
        } else {
            value = false;
        }
    } else if (name == "F1CE_PRACTICE_STOP") {
        g_practice_arm_garage = false;
        host::practice_stop();
        value = true;
    } else if (name == "F1CE_PROFILES_SYNC") {
        extern std::string savedata_profiles();
        std::string esc;
        for (char ch : savedata_profiles()) {
            if (ch == '\\' || ch == '"') { esc += '\\'; esc += ch; }
            else if (ch == '\n') esc += "\\n";
            else if (ch != '\r') esc += ch;
        }
        run_lua(c, L, "xmove(\"F1CE_PROFILES_RAW\", \"" + esc + "\")", "profiles_sync");
        value = true;
    } else if (name == "F1CE_PROFILE_CREATE") {
        extern void savedata_arm_create();
        savedata_arm_create();
        value = true;
    } else if (name.rfind("F1CE_DELETE_PROFILE:", 0) == 0) {
        extern void savedata_arm_delete(const std::string&);
        savedata_arm_delete(name.substr(20));
        value = true;
    } else if (name.rfind("F1CE_SET_PROFILE:", 0) == 0) {
        std::string rest = name.substr(17);
        size_t a = rest.find(':'), b = a != std::string::npos ? rest.find(':', a + 1) : std::string::npos;
        if (a != std::string::npos && b != std::string::npos)
            host::select_profile(rest.substr(0, a), rest.substr(a + 1, b - a - 1), rest.substr(b + 1));
        value = true;
    } else if (name.rfind("F1CE_LAUNCH:", 0) == 0) {
        host::native_launch(name.substr(12));
        value = true;
    } else if (name.rfind("F1CE_PAD_MACRO:", 0) == 0) {
        extern void queue_pad_macro(const std::string&);
        queue_pad_macro(name.substr(15));
        value = true;
    } else if (name == "F1CE_PRACTICE_ARM") {
        g_practice_arm_garage = true;
        value = true;
    } else if (name == "F1CE_PRACTICE_GARAGE") {
        value = g_practice_arm_garage;
        g_practice_arm_garage = false;
    } else return false;
    const u32 top = ld32(L + 8);   // a C function always has room for its results
    st32(top, 1);                  // LUA_TBOOLEAN
    st32(top + 4, value ? 1 : 0);
    st32(L + 8, top + 8);
    c.r[3] = 1;
    return true;
}

// 0x5A566C print
bool lua_print_hook(PPUContext& c) {
    if (!g_print && !g_log && !g_auto_mode) return false;
    const u32 L = (u32)c.r[3];
    const int n = (int)(s32)call_code(c, kLuaGetTop, {L});
    std::string line;
    for (int i = 1; i <= n; i++) {
        const u32 s = (u32)call_code(c, kLuaToString, {L, (u64)i});
        if (i > 1) line += '\t';
        line += s ? gstr(s, 2048) : "?";
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line.rfind("[qa] ", 0) == 0) fprintf(stderr, "%s\n", line.c_str());   // tools/qa.mjs
    else if (g_print) LOG_I("lua: %s", line.c_str());
    c.r[3] = 0;
    return true;
}
