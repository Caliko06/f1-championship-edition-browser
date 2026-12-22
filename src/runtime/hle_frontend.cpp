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
      local text = type(menu.mMenuTextItems) == "table" and menu.mMenuTextItems[i] or nil
      names[i] = (label or text) == "FEEDBACK" and "fbFeedback" or type(items) == "table" and items[i] ~= nil and tostring(items[i]) or label ~= nil and tostring(label) or tostring(i)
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
      os.getenv("F1CE_BOOT_TURBO_END_MENU")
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
      if Q.onMainMenu and S.mainMenu == self then
        local okf, errf = pcall(H.fbRow, self)
        if not okf then H.report(errf) end
      end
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
      if Q.onMainMenu and S.mainMenu == self then
        local okf, errf = pcall(H.fbRow, self)
        if not okf then H.report(errf) end
      end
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
        pcall(H.olHide)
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
    local oke, editing = pcall(H.olEditing, self)
    if oke and editing then
      return
    end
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
    if os.getenv("F1CE_WEB") and not S.olBroken then
      local navOn = o.mShowNavButtons and o.mShowTitle ~= false and self.mButtons ~= nil and not os.getenv("F1CE_SCENE3D")
      local ok, err = pcall(H.olFrame, self, navOn)
      if not ok then
        -- never again this session: the page hears the online UI is gone
        S.olBroken = true
        H.report(err)
        if S.ol ~= nil then S.ol.vis = false end
        print("[ui] main 0")
      elseif navOn and not S.capBroken then
        local okc, errc = pcall(H.olKeycaps, self)
        if not okc then
          S.capBroken = true
          H.report(errc)
        end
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
  local out, players = {}, nil
  local pos = 1
  while pos <= string.len(raw) do
    local nl = string.find(raw, "\n", pos, true)
    local line = nl and string.sub(raw, pos, nl - 1) or string.sub(raw, pos)
    pos = nl and (nl + 1) or (string.len(raw) + 1)
    if string.sub(line, 1, 2) == "P|" then
      players = tonumber(string.sub(line, 3))
    elseif string.len(line) > 0 and line ~= "READY" then
      local p = {}
      local at = 1
      while at <= string.len(line) do
        local bar = string.find(line, "|", at, true)
        table.insert(p, bar and string.sub(line, at, bar - 1) or string.sub(line, at))
        at = bar and (bar + 1) or (string.len(line) + 1)
      end
      if p[1] and p[2] and p[5] then
        local ph = p[7] or ""
        table.insert(out, {kind = p[1], track = p[2], players = tonumber(p[3]) or 0, max = tonumber(p[4]) or 11, id = p[5],
                           pending = (p[6] == "1"), phase = ph, inRace = (ph == "racing"), host = p[8] or ""})
      end
    end
  end
  S.roomsRaw = raw
  S.roomsParsed = out
  S.players = players   -- drivers online (P|<n>, the Worker's /rooms/stream count); nil when the server sends none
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

-- FEEDBACK, one more row at the end of the Main Menu: it shares the Extras outcome (the pictures are keyed by outcome) and
-- opens the page's text box ("[ui] feedback open", index.html feedbackOpen).
function H.fbRow(m)
  if not os.getenv("F1CE_WEB") or os.getenv("F1CE_ONLINE_IMAGE") then return end
  local n = table.getn(m.mMenuTextItems)
  for i = 1, n do
    if m.mMenuTextItems[i] == "FEEDBACK" then return end
  end
  for _, k in ipairs(H.rows) do
    if type(m[k]) == "table" and m[k][n] ~= nil then m[k][n + 1] = m[k][n] end
  end
  m.mMenuTextItems[n + 1] = "FEEDBACK"
  if type(m.mMenuOutcomeItems) == "table" then m.mMenuOutcomeItems[n + 1] = "Extras" end
  if type(m.mHelpText) == "table" then m.mHelpText[n + 1] = "TELL US WHAT YOU THINK OR WHAT WENT WRONG" end
  if type(m.mMenuItemCount) == "number" then m.mMenuItemCount = n + 1 end
end

-- true when the selected row was FEEDBACK
function H.fbSelect(menu, idx)
  if menu.mMenuTextItems == nil or menu.mMenuTextItems[idx] ~= "FEEDBACK" then return false end
  if menu.mOutcomeSent == false and graph.is_top() then
    sfx.play(sfx.select)
    pcall(menu.resetAttract, menu)
    print("[ui] feedback open")
  end
  return true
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
      table.insert(items, {label = "FREE PRACTICE ONLINE", out = "mpPrac", help = "NO ACTIVE LOBBY - CREATE SESSION", action = "page", page = "prac"})
      table.insert(items, {label = "GRAND PRIX ONLINE", out = "mpGP", help = "OPEN A GRAND PRIX - EVERY DRIVER ONLINE IS CHALLENGED",
                           action = "page", page = "gp"})
    end
    -- the claimable online name (H.olNameRow keeps its label and help live)
    table.insert(items, {label = H.olNameLabel(H.uiState()), out = "mpName", help = "SELECT TO CLAIM AN ONLINE NAME", action = "name"})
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
    if a == 1 and P ~= nil and P.menu ~= nil and H.uiState().edit then
      return
    end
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
  if it == nil or P.refilling or m.mOutcomeSent == true or H.uiState().edit then
    return
  end
  if it.action == "name" then
    sfx.play(sfx.select)
    print("[ui] name edit")
  elseif it.action == "page" then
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
    pcall(H.olLaunch, it.spec)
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

-- Online presence (web) in the menus' own grammar. Main Menu: a "N ONLINE" badge with a red light after the
-- MULTIPLAYER label (red while the row is highlighted, the rows' grey otherwise; it follows the label's own position
-- and pen, which the menu enlarges on highlight), that row's help ticker (mHelpText) carrying the live sentence, and
-- while MULTIPLAYER is highlighted an ONLINE NOW table at the right in the Player Statistics grammar (chrome header,
-- zebra rows, grey labels right-aligned on a 168 px column, black values). The Multiplayer screen (H.mp*) shows the
-- same table; its DRIVER NAME row edits the claimable name: "[ui] name edit" hands the keyboard to the page, whose
-- state comes back through F1CE_UI_SYNC (name, claimed, edit, text, msg, avail, mobile), the row shows the typed text
-- and the status goes into its help ticker, and pad or menu input is dropped while editing (H.olEditing). "[ui] main
-- 1|0" tells the page when the Main Menu or the Multiplayer screen is up. The nav bar's PS3 prompts get the keyboard
-- key beside them (H.olKeycaps). Layout is a 1280x720 design, y down, mapped to gDimensionDefs (y up there: a
-- rectangle's y is its bottom edge, a texture's t runs from the picture's bottom).
-- the disc has no Monaco flag: Monaco's red over white is cut from Italy's own bands (H.olValue, row.mc)
H.trackFlag = {bahrain = "Bahrain", melbourne = "Australia", silverstone = "Britain", canada = "Canada", monza = "Italy",
               suzuka = "Japan", brazil = "Brazil", monaco = "Italy"}

function H.trackLabel(id)
  for i = 1, table.getn(H.tracks) do
    if H.tracks[i].id == id then return H.tracks[i].label end
  end
  return string.upper(id or "")
end

function H.uiState()
  os.getenv("F1CE_UI_SYNC")
  local raw = F1CE_UI_RAW or ""
  if S.uiRaw == raw and S.ui ~= nil then
    return S.ui
  end
  local u = {name = "", claimed = false, edit = false, text = "", msg = "", avail = "", mobile = false}
  local pos = 1
  while pos <= string.len(raw) do
    local nl = string.find(raw, "\n", pos, true)
    local line = nl and string.sub(raw, pos, nl - 1) or string.sub(raw, pos)
    pos = nl and (nl + 1) or (string.len(raw) + 1)
    local eq = string.find(line, "=", 1, true)
    if eq then
      local k, v = string.sub(line, 1, eq - 1), string.sub(line, eq + 1)
      if k == "name" or k == "text" or k == "msg" or k == "avail" then
        u[k] = string.upper(string.sub(v, 1, 24))
      elseif k == "claimed" or k == "edit" or k == "mobile" then
        u[k] = v == "1"
      end
    end
  end
  S.uiRaw = raw
  S.ui = u
  return u
end

function H.ease(t)
  if t <= 0 then return 0 end
  if t >= 1 then return 1 end
  local v = 1 - t
  return 1 - v * v * v
end

function H.olQa(s)
  if H.qa then print("[qa] online " .. s) end
end

-- a texture by path, loaded once (false when the wads lack it, so that piece is not drawn)
function H.olTex(path)
  local D = S.ol
  local t = D.tex[path]
  if t == nil then
    local ok, v = pcall(texture, path)
    t = ok and v or false
    if t then
      t:wrapu(texture.clamp)
      t:wrapv(texture.clamp)
    end
    D.tex[path] = t
  end
  return t
end

-- pens, colours (9 alpha steps each, so a fade never makes a colour per frame), sprites: made once, in the navigation
-- bar's own callback as the game makes its own
function H.olInit()
  local d = gDimensionDefs
  local D = {sw = d.screenWidth, sh = d.screenHeight, n = 0, spr = {}, tex = {}, flags = {}, ns = {}, vis = false,
             chal = "", chalAt = -9, lightsAt = -9, lightsOut = false, players = -1, panel = false, panelAt = -9,
             panelOffAt = -9, rows = {}, rc = {}, lastFetch = 0, capW = {}, hc = {}, nc = {}}
  S.ol = D
  D.kx, D.ky = D.sw / 1280, D.sh / 720
  D.yup = gLayoutDefs.okButY < D.sh / 2
  D.small, D.med, D.lab, D.tick = pen(gFonts.Small), pen(gFonts.Medium), pen(gFonts.Small), pen(gFonts.Small)
  D.tiny = pen(gFonts.Tiny or gFonts.Small)
  local pens = {D.small, D.med, D.lab, D.tick, D.tiny}
  for i = 1, 5 do
    pens[i]:scalex(1)
    pens[i]:alignv(pen.alignbottom)
    pens[i]:alignh(pen.alignleft)
    pens[i]:subpixels(true)
  end
  D.lab:alignh(pen.alignright)
  D.tick:alignh(pen.aligncentre)
  D.pos = point(0, 0)
  D.C = {}
  local defs = {ink = {17, 17, 17, 1}, grey = {128, 128, 128, 1}, lab = {138, 138, 138, 1}, red = {225, 6, 0, 1},
                green = {31, 157, 58, 1}, white = {255, 255, 255, 1}, shadow = {150, 150, 150, 0.7},
                dark = {0, 0, 0, 0.85}}
  for name, c in pairs(defs) do
    local t = {}
    for k = 0, 8 do t[k] = colour(c[1], c[2], c[3], math.floor(k * 255 / 8 * c[4])) end
    D.C[name] = t
  end
  H.olInitArt(D)
  D.liveW = D.tiny:width("LIVE") / D.kx
  H.olQa("init sw=" .. tostring(D.sw) .. " sh=" .. tostring(D.sh) .. " small=" .. tostring(D.small:height(gFonts.LetterAUniCode)) ..
         " tiny=" .. tostring(D.tiny:height(gFonts.LetterAUniCode)))
  H.olQa("art lights=" .. tostring(D.lightsTex ~= false) .. " tick=" .. tostring(D.tickTex ~= false) .. " bar=" ..
         tostring(D.barTex ~= false) .. " cap=" .. tostring(D.capEnd ~= false and D.capMid ~= false) .. " dot=" .. tostring(D.dotTex ~= false))
end

function H.olInitArt(D)
  for i = 1, 96 do D.spr[i] = sprite() end
  D.lightsTex = H.olTex("HUD/Textures/HUD06_PS3_startlights.pct")
  D.tickTex = H.olTex("Frontend/Textures/Tick.pct")
  D.barTex = H.olTex("Frontend/Textures/Table_Header_Bar.pct")
  D.capEnd = H.olTex("Frontend/Textures/Btn_White_End.pct")
  D.capMid = H.olTex("Frontend/Textures/Btn_White_Mid.pct")
  -- the track map's red car dot (16 x 16, top-left cell of the 64 x 128 atlas, t from the top): the badge's live dot
  D.dotTex = H.olTex("HUD/Textures/MapTeamIcon06.pct")
  D.lt, D.cap = {}, {}
  for i = 1, 6 do D.lt[i] = sprite() end
  for i = 1, 6 do D.cap[i] = sprite() end
  D.flag, D.flag2, D.tickS, D.bar, D.dot = sprite(), sprite(), sprite(), sprite(), sprite()
  if D.dotTex then D.dot:texture(D.dotTex) end
  if D.lightsTex then for i = 1, 6 do D.lt[i]:texture(D.lightsTex) end end
  if D.tickTex then D.tickS:texture(D.tickTex) end
  if D.barTex then D.bar:texture(D.barTex) end
  if D.capEnd and D.capMid then
    for i = 1, 6 do D.cap[i]:texture(math.mod(i, 3) == 2 and D.capMid or D.capEnd) end
  end
end

function H.dX(x)
  return x * S.ol.kx
end

function H.dY(y)
  local D = S.ol
  if D.yup then return D.sh - y * D.ky end
  return y * D.ky
end

-- design y (down) of a screen y (gDimensionDefs units)
function H.dYs(y)
  local D = S.ol
  if D.yup then return (D.sh - y) / D.ky end
  return y / D.ky
end

-- a filled box from its top-left corner, design units
function H.dBox(x, y, w, h, r, g, b, a)
  local D = S.ol
  D.n = D.n + 1
  local sp = D.spr[D.n]
  if sp == nil or w <= 0 or h <= 0 or a <= 0 then return end
  sp:colour(r, g, b, a)
  if D.yup then
    sp:rectangle(H.dX(x), H.dY(y + h), w * D.kx, h * D.ky)
  else
    sp:rectangle(H.dX(x), H.dY(y), w * D.kx, h * D.ky)
  end
  sp:draw()
end

-- a textured quad from its top-left corner; the texture region is s0..s1 across and y0..y1 down from the picture's top
function H.dQuad(sp, x, y, w, h, s0, s1, y0, y1)
  local D = S.ol
  if w <= 0 or h <= 0 then return end
  if D.yup then
    sp:rectangle(H.dX(x), H.dY(y + h), w * D.kx, h * D.ky)
  else
    sp:rectangle(H.dX(x), H.dY(y), w * D.kx, h * D.ky)
  end
  sp:sts(s0, 1 - y1, s1 - s0, y1 - y0)
  sp:draw()
end

-- text with its pen bottom at design y; shadow = true (the menus' grey drop shadow) or a colour table; returns its width
function H.dText(p, s, x, y, col, k, shadow)
  local D = S.ol
  D.pos.x = H.dX(x)
  D.pos.y = H.dY(y)
  if shadow and S.penShadow ~= nil and k > 0 then
    S.penShadow.DrawShadow(s, col[k], (shadow == true and D.C.shadow or shadow)[k], p, D.pos)
  end
  p:position(D.pos)
  p:colour(col[k])
  p:draw(s)
  return p:width(s) / D.kx
end

function H.olNum(n)
  local D = S.ol
  local s = D.ns[n]
  if s == nil then
    s = tostring(n)
    D.ns[n] = s
  end
  return s
end

function H.olMainUp()
  local m = S.mainMenu
  if not Q.onMainMenu or m == nil or m.mOutcomeSent == true or H.confirmOpen() then return false end
  return graph.is_top() and S.mpPractice == nil and S.autoPractice == nil
end

function H.olMpUp()
  local P = S.mp
  return P ~= nil and P.menu ~= nil and P.menu.mOutcomeSent ~= true and S.mpPractice == nil and graph.is_top()
end

-- the Multiplayer screen with the name field open: its rows, select and back are the page's keyboard's, not the pad's
function H.olEditing(menu)
  return S.mp ~= nil and S.mp.menu == menu and H.uiState().edit
end

function H.olFlag(id)
  local D = S.ol
  local t = D.flags[id]
  if t == nil then
    local name = H.trackFlag[id]
    t = name and H.olTex("Frontend/Textures/Profile/Flags/" .. name .. ".pct") or false
    D.flags[id] = t
  end
  return t
end

-- the start-light gantry: five cells of HUD06_PS3_startlights (4 x 2 atlas, top row: lit red, dark, lit green);
-- red / green = how many lights show that colour from the left, the rest dark
function H.olLights(x, y, size, red, green, a)
  local D = S.ol
  local step = size + 2
  H.dBox(x - 3, y - 3, 5 * step + 4, size + 6, 20, 23, 27, a)
  if not D.lightsTex then return end
  for i = 1, 5 do
    local col = 0.25
    if i <= green then col = 0.5 elseif i <= red then col = 0 end
    D.lt[i]:colour(255, 255, 255, a)
    H.dQuad(D.lt[i], x + (i - 1) * step, y, size, size, col + 0.004, col + 0.246, 0.004, 0.496)
  end
end

-- the "N ONLINE" badge after the MULTIPLAYER label, on the label's own position and pen
function H.olBadge(m, i, now)
  local D = S.ol
  local o = m.mMenuObjects ~= nil and m.mMenuObjects[i] or nil
  local b = o ~= nil and o.mButton or nil
  if D.players < 0 or b == nil or b.mTextPosition == nil or b.mPen == nil then return end
  local hi = o.mState == 1
  local p = hi and D.small or D.tiny
  local lh, bh = b.mPen:height(gFonts.LetterAUniCode), p:height(gFonts.LetterAUniCode)
  local x = (b.mTextPosition.x + o:getNameWidth()) / D.kx + (hi and 18 or 12)
  -- capitals centred on the label's: both pens put them at about 0.53 of their height above the pen's bottom
  local yc = H.dYs(b.mTextPosition.y + 0.53 * lh)
  local k = 8
  local ct = now - D.chalAt
  if ct < 0.6 and math.mod(math.floor(ct / 0.15), 2) == 1 then k = 2 end
  local ds = bh * 0.56 / D.ky
  if D.dotTex then
    D.dot:colour(255, 255, 255, math.floor(k * 255 / 8))
    H.dQuad(D.dot, x, yc - ds / 2, ds, ds, 0.5 / 64, 15.5 / 64, 0.5 / 128, 15.5 / 128)
  end
  if D.badgeN ~= D.players then
    D.badgeN = D.players
    D.badge = D.players .. " ONLINE"
  end
  H.dText(p, D.badge, x + ds + 6, yc + 0.53 * bh / D.ky, hi and D.C.red or D.C.grey, k, true)
end

-- MULTIPLAYER's help ticker: the live sentence (the game's own text while nothing is known)
function H.olHelpMain(m, i, r, u)
  local D = S.ol
  local c = D.hc
  if D.help0 == nil then D.help0 = m.mHelpText ~= nil and m.mHelpText[i] or false end
  if c.rr ~= S.roomsRaw or c.ur ~= S.uiRaw or c.pl ~= D.players then
    c.rr, c.ur, c.pl = S.roomsRaw, S.uiRaw, D.players
    local s = nil
    if r ~= nil then
      local race = (r.kind == "gp" and "GRAND PRIX " or "FREE PRACTICE ") .. H.trackLabel(r.track) .. " " .. r.players .. "/" .. r.max
      if r.host ~= "" and string.upper(r.host) ~= u.name then
        s = string.upper(r.host) .. " CHALLENGES YOU - " .. race .. " - SELECT MULTIPLAYER TO JOIN"
      elseif r.inRace then
        s = race .. " IN RACE - SELECT MULTIPLAYER TO QUEUE"
      else
        s = race .. " - SELECT MULTIPLAYER TO JOIN"
      end
    elseif D.players >= 0 then
      s = D.players .. (D.players == 1 and " DRIVER ONLINE" or " DRIVERS ONLINE") .. " - SELECT MULTIPLAYER TO RACE THEM"
    end
    c.s = s or D.help0
  end
  if c.s and m.mHelpText ~= nil and m.mHelpText[i] ~= c.s then
    m.mHelpText[i] = c.s
    H.olQa("help " .. tostring(c.s))
    if m.mCurrentMenuItem == i and gNavigationHelp ~= nil then gNavigationHelp.setText(c.s) end
  end
end

-- the Multiplayer screen's DRIVER NAME row: the name, or the typed text with a caret; its status in the help ticker
function H.olNameLabel(u)
  return "DRIVER NAME   " .. (u.name ~= "" and u.name or "NOT SET")
end

function H.olNameRow(m, u, now)
  local D = S.ol
  local P = S.mp
  local idx = nil
  for i = 1, table.getn(P.items or {}) do
    if P.items[i].out == "mpName" then idx = i end
  end
  local o = idx and m.mMenuObjects ~= nil and m.mMenuObjects[idx] or nil
  if o == nil then return end
  local c = D.nc
  local blink = u.edit and math.mod(math.floor(now * 2.2), 2) == 0
  if c.ed ~= u.edit or c.tx ~= u.text or c.bl ~= blink or c.nm ~= u.name or c.o ~= o then
    c.ed, c.tx, c.bl, c.nm, c.o = u.edit, u.text, blink, u.name, o
    local lbl = u.edit and ("DRIVER NAME   " .. u.text .. (blink and "_" or "")) or H.olNameLabel(u)
    o.mLTitle, o.mTitle = lbl, lbl
    m.mMenuTextItems[idx] = lbl
  end
  local s
  if u.edit then
    s = u.msg ~= "" and u.msg or "TYPE A NAME - ENTER CLAIMS IT"
  else
    s = u.claimed and "YOUR ONLINE NAME IS CLAIMED - SELECT TO CHANGE IT" or "SELECT TO CLAIM AN ONLINE NAME"
  end
  if m.mHelpText ~= nil and m.mHelpText[idx] ~= s then
    m.mHelpText[idx] = s
    if m.mCurrentMenuItem == idx and gNavigationHelp ~= nil then gNavigationHelp.setText(s) end
  end
end

-- the ONLINE NOW rows, rebuilt only when what they show changed: {lab, kind, a, b, bc, flag, tick}
function H.olRows(r, u, mp, launching)
  local D = S.ol
  local c = D.rc
  if c.rr == S.roomsRaw and c.ur == S.uiRaw and c.pl == D.players and c.mp == mp and c.la == launching and c.lo == D.lightsOut then
    return D.rows
  end
  c.rr, c.ur, c.pl, c.mp, c.la, c.lo = S.roomsRaw, S.uiRaw, D.players, mp, launching, D.lightsOut
  local rows = {}
  table.insert(rows, {lab = "Drivers online", kind = "big", a = D.players >= 0 and H.olNum(D.players) or "-"})
  if r ~= nil then
    local race = (r.kind == "gp" and "GRAND PRIX - " or "FREE PRACTICE - ") .. H.trackLabel(r.track)
    table.insert(rows, {lab = "Live race", a = race, flag = H.olFlag(r.track), mc = r.track == "monaco"})
    local ph = "IN LOBBY"
    if r.inRace then ph = "RACING" elseif r.pending then ph = "OPENING" elseif r.phase == "countdown" then ph = "STARTING" end
    table.insert(rows, {lab = "Grid", kind = "grid", a = r.players .. "/" .. r.max .. "  -  " .. ph})
    if r.host ~= "" then
      local mine = string.upper(r.host) == u.name
      table.insert(rows, {lab = "Host", a = string.upper(r.host), b = mine and "YOU" or "CHALLENGES YOU", bc = mine and D.C.grey or D.C.red})
    end
  else
    table.insert(rows, {lab = "Live race", a = mp and "NONE - OPEN A GRAND PRIX" or "NONE - OPEN ONE IN MULTIPLAYER"})
    if launching and D.lightsAt > 0 then
      table.insert(rows, {lab = "Grid", kind = "grid", a = D.lightsOut and "LIGHTS OUT" or "LOCKING YOUR LOBBY"})
    end
  end
  if not u.mobile then
    table.insert(rows, {lab = "Your name", a = u.name ~= "" and u.name or "NOT SET", tick = u.claimed,
                        b = u.claimed and "CLAIMED" or "UNCLAIMED", bc = u.claimed and D.C.green or D.C.grey})
  end
  D.rows = rows
  return rows
end

-- one row's value from the column at x (design), row top at top
function H.olValue(row, x, top, k, now, r, launching)
  local D = S.ol
  local a = math.floor(k * 255 / 8)
  if row.kind == "big" then
    H.dText(D.med, row.a, x, top + 33, D.C.ink, k, true)
    return
  end
  if row.flag then
    D.flag:texture(row.flag)
    D.flag:colour(255, 255, 255, a)
    if row.mc then
      D.flag2:texture(row.flag)
      D.flag2:colour(255, 255, 255, a)
      H.dQuad(D.flag, x, top + 11, 26, 6.5, 0.72, 0.95, 0.05, 0.95)
      H.dQuad(D.flag2, x, top + 17.5, 26, 6.5, 0.42, 0.58, 0.05, 0.95)
    else
      H.dQuad(D.flag, x, top + 11, 26, 13, 0.01, 0.99, 0.02, 0.98)
    end
    x = x + 34
  end
  if row.kind == "grid" then
    local red, green = 0, 0
    if launching and D.lightsAt > 0 then
      if not D.lightsOut then red = math.floor((now - D.lightsAt) / 0.12) + 1 end
      if red > 5 then red = 5 end
    elseif r ~= nil and (r.inRace or r.phase == "countdown") then
      green = 5
    elseif r ~= nil then
      red = math.ceil(5 * r.players / (r.max > 0 and r.max or 11))
      if red < 1 then red = 1 end
      if red > 5 then red = 5 end
    end
    H.olLights(x + 3, top + 9, 18, red, green, a)
    x = x + 5 * 20 + 16
  end
  local w = H.dText(D.small, row.a, x, top + 28, D.C.ink, k, true)
  if row.b then
    local bx = x + w + 10
    if row.tick and D.tickTex then
      D.tickS:colour(31, 157, 58, a)
      H.dQuad(D.tickS, bx, top + 9, 18, 18, 0, 1, 0, 1)
      bx = bx + 22
    end
    H.dText(D.tiny, row.b, bx, top + 27, row.bc, k, false)
  end
end

-- the chrome header: Table_Header_Bar's gradient darkened, the red double slash, ONLINE NOW and the LIVE tag
function H.olHeader(x, y, w, k)
  local D = S.ol
  local a = math.floor(k * 255 / 8)
  if D.barTex then
    D.bar:colour(84, 84, 84, a)
    H.dQuad(D.bar, x, y, w, 36, 0.02, 0.98, 0.01, 19 / 32)
  else
    H.dBox(x, y, w, 36, 32, 32, 32, a)
  end
  H.dBox(x, y + 35, w, 1, 0, 0, 0, a)
  for s = 0, 1 do
    for j = 0, 5 do
      H.dBox(x + 11 + s * 8 + (5 - j) * 1.7, y + 4 + j * 4.7, 4, 5.2, 225, 6, 0, a)
    end
  end
  H.dText(D.small, "ONLINE NOW", x + 36, y + 28, D.C.white, k, D.C.dark)
  local tx = x + w - 14 - D.liveW - 12
  H.dBox(tx, y + 10, D.liveW + 12, 17, 225, 6, 0, a)
  H.dText(D.tiny, "LIVE", tx + 6, y + 26, D.C.white, k, false)
end

-- ONLINE NOW at the right (x 664, y 352, 566 wide, header and rows 36): in from the right in 220 ms with the rows 40 ms
-- apart, out in a 150 ms fade
function H.olPanel(rows, now, r, launching)
  local D = S.ol
  local a, t = 1, 9
  if D.panel then
    t = now - D.panelAt
  else
    a = 1 - (now - D.panelOffAt) / 0.15
    if a <= 0 then return end
  end
  local n = table.getn(rows)
  local x0, y0, w = 664, 352, 566
  local e0 = H.ease(t / 0.22)
  local xs = x0 + 90 * (1 - e0)
  H.dBox(xs + 4, y0 + 6, w, 36 * (n + 1), 0, 0, 0, math.floor(60 * a * e0))
  H.olHeader(xs, y0, w, math.floor(a * e0 * 8 + 0.5))
  for i = 1, n do
    local ei = H.ease((t - 0.04 * i) / 0.22)
    local xi = x0 + 90 * (1 - ei)
    local top = y0 + 36 * i
    local ki = math.floor(a * ei * 8 + 0.5)
    local z = math.mod(i, 2) == 1 and 246 or 228
    H.dBox(xi, top, w, 36, z, z, z, math.floor(237 * a * ei))
    if ki > 0 then
      H.dText(D.lab, rows[i].lab, xi + 152, top + 27, D.C.lab, ki, false)
      H.olValue(rows[i], xi + 168, top, ki, now, r, launching)
    end
  end
end

function H.olShow(want, now)
  local D = S.ol
  if want and not D.panel then
    D.panel, D.panelAt = true, now
    H.olQa("panel 1")
  elseif not want and D.panel then
    D.panel, D.panelOffAt = false, now
    H.olQa("panel 0")
  end
end

function H.olMpIndex(m)
  local out = m.mMenuOutcomeItems
  if out == nil then return nil end
  for i = 1, table.getn(out) do
    if out[i] == "MultiPlayer" then return i end
  end
  return nil
end

-- every frame of the navigation bar (web)
function H.olFrame(nb, navOn)
  local D = S.ol
  if D == nil then
    if not navOn then return end
    H.olInit()
    D = S.ol
  end
  D.n = 0
  local now = H.now()
  local main = navOn and H.olMainUp()
  local mp = navOn and not main and H.olMpUp()
  local on = main or mp
  if on then
    D.offAt = nil
    if not D.vis then
      D.vis = true
      print("[ui] main 1")
    end
  elseif D.vis then
    -- the page hears 0 only once the screens are gone for 0.25 s (Main Menu <-> Multiplayer swaps one frame apart)
    D.offAt = D.offAt or now
    if now - D.offAt >= 0.25 then
      D.vis = false
      print("[ui] main 0")
    end
  end
  if not on then
    D.panel, D.panelOffAt = false, -9
    if navOn and not S.mp then H.olTicker(now) end
    return
  end
  local r = H.parseRooms()[1]
  local u = H.uiState()
  if main and now - D.lastFetch >= 15 then
    D.lastFetch = now
    os.getenv("F1CE_ROOMS_FETCH")
  end
  if S.players ~= nil and S.players ~= D.players then D.players = S.players end
  if D.lightsAt > 0 and not D.lightsOut and now - D.lightsAt >= 0.9 then
    D.lightsOut = true
    H.olQa("lights out")
  end
  H.olChallenge(r, u, now)
  local launching = mp and S.mp.launching == true
  if main then
    local m = S.mainMenu
    local i = H.olMpIndex(m)
    if i == nil then return end
    H.olBadge(m, i, now)
    H.olHelpMain(m, i, r, u)
    H.olShow(m.mMenuObjects ~= nil and m.mMenuObjects[i] ~= nil and m.mMenuObjects[i].mState == 1, now)
  else
    H.olShow(true, now)
    H.olNameRow(S.mp.menu, u, now)
  end
  H.olPanel(H.olRows(r, u, mp, launching), now, r, launching)
end

-- a new challenge (another driver's open lobby): flashes the badge
function H.olChallenge(r, u, now)
  local D = S.ol
  if D.keyRr == S.roomsRaw and D.keyUr == S.uiRaw then return end
  D.keyRr, D.keyUr = S.roomsRaw, S.uiRaw
  local key = ""
  if r ~= nil and not r.inRace and r.host ~= "" and string.upper(r.host) ~= u.name then key = r.id .. ":" .. r.host .. ":" .. r.track end
  if key ~= D.chal then
    D.chal = key
    if key ~= "" then
      D.chalAt = now
      H.olQa("challenge " .. key)
    end
  end
end

-- the Multiplayer screen started a launch: a CHALLENGE (hosting a Grand Prix) runs the GRID row's start lights
function H.olLaunch(spec)
  local D = S.ol
  H.olQa("launch " .. spec)
  if D ~= nil and string.find(spec, ":host:", 1, true) then
    D.lightsAt = H.now()
    D.lightsOut = false
  end
end

-- the Main Menu left: the page hears 0 now, unless it left for the Multiplayer screen (still "main" for the page)
function H.olHide()
  local D = S.ol
  if D ~= nil and D.vis then
    D.panel = false
    if S.mp == nil then
      D.vis = false
      print("[ui] main 0")
    end
  end
end

-- other menus: a live challenge as one line in the title bar
function H.olTicker(now)
  if os.getenv("F1CE_ONLINE_IMAGE") then return end
  local r = H.parseRooms()[1]
  if r == nil or r.inRace or r.host == "" then return end
  local u = H.uiState()
  local host = string.upper(r.host)
  if host == u.name then return end
  local D = S.ol
  if D.tickRaw ~= S.roomsRaw then
    D.tickRaw = S.roomsRaw
    local s = host .. " CHALLENGES YOU  -  " .. (r.kind == "gp" and "GRAND PRIX " or "FREE PRACTICE ")
    s = s .. H.trackLabel(r.track) .. "  " .. r.players .. "/" .. r.max
    D.tickTxt = s .. "  -  MAIN MENU TO JOIN"
  end
  local pulse = 0.5 + 0.5 * math.sin(now * 4.4)
  local w = D.tick:width(D.tickTxt) / D.kx
  if D.dotTex then
    D.dot:colour(255, 255, 255, math.floor(255 * (0.35 + 0.65 * pulse)))
    H.dQuad(D.dot, 640 - w / 2 - 18, 37, 11, 11, 0.5 / 64, 15.5 / 64, 0.5 / 128, 15.5 / 128)
  end
  H.dText(D.tick, D.tickTxt, 640, 50, D.C.white, 8, true)
end

-- the keyboard key beside each nav bar prompt. NavigationButtons keeps two prompts, mButtons.ok (Btn_Cross, or
-- Btn_Circle when game.IsCircleSelect()) and mButtons.cancel (the other), each {text, position, offset, button}; the
-- host's menu keys (host_web.cpp) are Cross = ENTER and Circle = ESC. The keycap (Btn_White_End | Mid | End mirrored,
-- Tiny black capitals) goes after the glyph: right of OK's glyph (the prompt moves left by the keycap's width so it
-- keeps its margin) and between CANCEL's glyph and its text (the text moves right).
function H.olKeycaps(nb)
  local D = S.ol
  local bs = nb.mButtons
  if D == nil or bs == nil then return end
  local mobile = H.uiState().mobile
  if D.circleOk == nil then
    local ok, v = pcall(game.IsCircleSelect)
    D.circleOk = ok and v == true
  end
  H.olCap(bs.ok, D.circleOk and "ESC" or "ENTER", 1, mobile)
  H.olCap(bs.cancel, D.circleOk and "ENTER" or "ESC", 4, mobile)
end

function H.olCap(b, key, si, mobile)
  local D = S.ol
  if b == nil or type(b.position) ~= "table" then return end
  local d = gDimensionDefs
  local w = D.capW[key]
  if w == nil then
    w = D.tiny:width(key) / D.kx + 16
    D.capW[key] = w
  end
  local ok = si == 1
  if b.f1ceX0 == nil then b.f1ceX0, b.f1ceOff0 = b.position.x, b.offset or 0 end
  local shift = (mobile or b.text == nil or not D.capEnd) and 0 or (w + 6) * D.kx
  if ok then b.position.x = b.f1ceX0 - shift else b.offset = b.f1ceOff0 + shift end
  if shift == 0 then return end
  local gw, gh = d.buttonWidth / D.kx, d.buttonHeight / D.ky
  local gx, gtop = b.position.x / D.kx, H.dYs(b.position.y + d.buttonHeight)
  local h = gh * 0.74
  local x, top = gx + gw + 6, gtop + (gh - h) / 2
  local cw = h * 30 / 60
  for i = si, si + 2 do D.cap[i]:colour(255, 255, 255, 255) end
  H.dQuad(D.cap[si], x, top, cw, h, 34 / 64, 1, 2 / 64, 62 / 64)
  -- the mirrored end lands a pixel right of where an unmirrored one would: the flat middle runs under it
  H.dQuad(D.cap[si + 1], x + cw, top, w - 2 * cw + 2, h, 0.25, 0.75, 2 / 64, 62 / 64)
  H.dQuad(D.cap[si + 2], x + w - cw, top, cw, h, 1, 34 / 64, 2 / 64, 62 / 64)
  H.dText(D.tiny, key, x + 8, top + h / 2 + 0.53 * D.tiny:height(gFonts.LetterAUniCode) / D.ky, D.C.ink, 8, false)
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
      if ok and H.fbSelect(menu, idx) then
        return
      end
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
  if name == "DoStartScreen" then
    os.getenv("F1CE_BOOT_TURBO_END")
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
//
// F1CE_BOOT_TURBO=<n> (default 4, 1 = off): the EBOOT's boot, from the first vblank until the start screen
// (DoStartScreen), takes no input; after the front end's loading thread ends it waits ~0.55 s on time-based fades. In
// that window the guest clock runs n times as fast (M4, x4: DoStartScreen 3.20 -> 3.00 s). Closed by DoStartScreen, by
// any menu activation (input from there on runs at 1x: the 297b251 pad-macro lesson), or by its real-time cap.
// ONLINE.BIN keeps its own boot window (hle_online_qa.cpp). Vblanks stay at 59.94 Hz: dividing them as well (240 fps
// loading screen) took CPU from the loader and moved DoStartScreen later, 3.20 -> 3.43 s.
//
// The guest clock is piecewise linear: guest(us) = us + off + (speed - 1) * (us - anchor). Opening or closing a
// window re-anchors at that instant with the new speed (the larger of the open windows'), so it never jumps back.
namespace {
constexpr u64 kHandoffCapUs = 5000000;   // real time: covers multi-menu auto-practice & online boot chains
constexpr u64 kTurboCapUs = 6000000;     // real time: the boot to the start screen is ~3 s on a cold desktop
double handoff_speed() {
    static const double v = [] {
        const char* e = getenv("F1CE_HANDOFF_SPEED");
        const double x = e ? atof(e) : 6.0;
        return x >= 1.0 && x <= 20.0 ? x : 6.0;
    }();
    return v;
}
u32 turbo_div() {
    static const u32 v = [] {
        const char* e = getenv("F1CE_BOOT_TURBO");
        const int x = e ? atoi(e) : 4;
        return (u32)std::clamp(x, 1, 8);
    }();
    return v;
}
std::mutex g_clock_mtx;
std::atomic<bool> g_clock_window{false};       // any window open: frontend_clock_us takes the lock
std::atomic<u64> g_clock_off{0};               // guest - real at the anchor (us gained so far)
std::atomic<u64> g_race_outcome{0};            // real us of the race outcome, until its track file opens
std::atomic<bool> g_turbo{false};
std::atomic<u64> g_turbo_until{0};             // real us of the turbo window's cap
u64 g_anchor = 0;                              // real us of the last re-anchor (under g_clock_mtx)
double g_speed = 1.0;
bool g_handoff = false;
u64 g_handoff_start = 0, g_turbo_start = 0;

// (under g_clock_mtx) bank the time gained since the anchor and continue at the open windows' speed from t
void reanchor(u64 t) {
    const u64 w = t > g_anchor ? t - g_anchor : 0;
    g_clock_off.store(g_clock_off.load(std::memory_order_relaxed) + (u64)((g_speed - 1.0) * w), std::memory_order_relaxed);
    g_anchor = t;
    const bool turbo = g_turbo.load(std::memory_order_relaxed);
    g_speed = std::max(g_handoff ? handoff_speed() : 1.0, turbo ? (double)turbo_div() : 1.0);
    g_clock_window.store(g_handoff || turbo, std::memory_order_release);
}
void close_handoff(u64 t, const char* why) {
    reanchor(t);
    g_handoff = false;
    reanchor(t);
    LOG_I("frontend: race start fast clock closed %s after %.2f s", why, (t - g_handoff_start) / 1e6);
}
void close_turbo(u64 t, const char* why) {
    reanchor(t);
    g_turbo.store(false, std::memory_order_relaxed);
    reanchor(t);
    printf("[perf] boot turbo x%u closed %s after %.2f s\n", turbo_div(), why, (t - g_turbo_start) / 1e6);
}
// (under g_clock_mtx) windows whose cap passed by `now` close at their cap instant, earliest first
void settle_caps(u64 now) {
    for (;;) {
        // ONLINE.BIN: a cold or loaded boot crosses 5 s before unityLocalHome and lost 6x mid-login; its window is
        // closed by page (every lobby / DME page in online_wad_probe), the cap only guards a stuck boot
        const u64 cap = g_online_image ? 15'000'000ull : kHandoffCapUs;
        const u64 h = g_handoff ? g_handoff_start + cap : ~0ull;
        const u64 v = g_turbo.load(std::memory_order_relaxed) ? g_turbo_until.load(std::memory_order_relaxed) : ~0ull;
        const u64 t = std::min(h, v);
        if (t > now) return;
        if (t == h) close_handoff(t, "by its time cap");
        else close_turbo(t, "by its time cap");
    }
}
}  // namespace

u64 frontend_clock_us(u64 us) {
    if (!g_clock_window.load(std::memory_order_acquire)) return us + g_clock_off.load(std::memory_order_relaxed);
    std::lock_guard lk(g_clock_mtx);
    settle_caps(us);
    const u64 w = us > g_anchor ? us - g_anchor : 0;
    return us + g_clock_off.load(std::memory_order_relaxed) + (u64)((g_speed - 1.0) * w);
}

// hle_gcm.cpp: the EBOOT's first vblank opens the boot turbo window (once per process)
void frontend_turbo_begin() {
    static bool once = false;   // (vblank_thread starts once per process)
    if (once || g_online_image || turbo_div() <= 1) return;
    once = true;
    std::lock_guard lk(g_clock_mtx);
    const u64 now = time_usec();
    reanchor(now);
    g_turbo_start = now;
    g_turbo_until.store(now + kTurboCapUs, std::memory_order_relaxed);
    g_turbo.store(true, std::memory_order_release);
    reanchor(now);
    printf("[perf] boot turbo: guest clock x%u until the start screen\n", turbo_div());
}

// the page's curtain lifted (host_web.cpp f1ce_boot_visible): the player sees the game, so the boot clock closes
// (hle_gcm.cpp vblank_thread). The shader prelink (and the pipeline warm-up after it) starts here since 2026-12-18
// (rsx_gl.cpp prelink_step: on D3D11 it held the first picture 10-80 s); an earlier deferral had made the race start's
// 289 texture uploads take 1.2-2.6 s, not seen again (quick race 29.7 fps, no stall over 0.5 s, M4).
std::atomic<bool> g_boot_visible{false};
extern std::atomic<int> g_async_render_active;   // core.cpp

// the boot turbo is open and no loading screen renders (AsyncRender): vblanks may run fast (hle_gcm.cpp), the guest's
// timed sleeps shrink (lv2.cpp timer_usleep) and the page gets at most 30 presents per second (host_web.cpp gl_swap)
bool frontend_turbo_fast() {
    return g_turbo.load(std::memory_order_acquire) && !g_boot_visible.load(std::memory_order_relaxed) &&
           g_async_render_active.load(std::memory_order_relaxed) == 0 &&
           time_usec() < g_turbo_until.load(std::memory_order_relaxed);
}
u32 frontend_turbo_div() { return turbo_div(); }

// DoStartScreen or a menu activation: the boot reached something the player can answer
void frontend_turbo_end(const char* why) {
    if (!g_turbo.load(std::memory_order_acquire)) return;
    std::lock_guard lk(g_clock_mtx);
    const u64 now = time_usec();
    settle_caps(now);
    if (g_turbo.load(std::memory_order_relaxed)) close_turbo(now, why);
}

void frontend_handoff_begin() {
    u64 none = 0;
    g_race_outcome.compare_exchange_strong(none, time_usec());
    if (handoff_speed() <= 1.0) return;
    std::lock_guard lk(g_clock_mtx);
    const u64 now = time_usec();
    settle_caps(now);
    if (g_handoff) return;
    reanchor(now);
    g_handoff = true;
    g_handoff_start = now;
    reanchor(now);
    LOG_I("frontend: race start fast clock x%.1f", handoff_speed());
}

// a menu activated: the outcome led to another screen, not to a track; close keeping the offset (monotonic clock)
void frontend_handoff_end() {
    g_race_outcome.store(0);
    std::lock_guard lk(g_clock_mtx);
    const u64 now = time_usec();
    settle_caps(now);
    if (g_handoff) close_handoff(now, "by a menu");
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
    const u64 now = time_usec();
    settle_caps(now);
    if (g_handoff) close_handoff(now, "at the track file");
}

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
bool player_driving();   // hle_mfd.cpp
// pre_web.js: the periodic IndexedDB store of the saves waits while the player drives (a plain atomic read, safe from the
// page's main thread)
extern "C" EMSCRIPTEN_KEEPALIVE int f1ce_player_driving() { return player_driving() ? 1 : 0; }
#endif

// Full collections of a lua_State (1 MiB pool) by growth, not by level: a fixed "live >= 560 KB" fired two full GCs
// on every script once the menus' live set sat above it (351 at boot). Now a full GC runs when the heap grew 256 KB
// past the last one's result, between 560 KB (the old bar) and 768 KB (keeps 256 KB of the pool free for a load).
static void lua_gc_if_grown(PPUContext& c, u32 L, u64 kb) {
    thread_local u32 marks_L[8];
    thread_local u64 marks_kb[8];
    thread_local unsigned marks_n;
    unsigned i = 0;
    while (i < marks_n && marks_L[i] != L) i++;
    if (i == marks_n) {
        i = marks_n < 8 ? marks_n++ : 7;
        marks_L[i] = L;
        marks_kb[i] = 560;
    }
    if (kb < marks_kb[i]) return;
    call_code(c, kLuaGC, {L, 2, 0});
    marks_kb[i] = std::clamp<u64>(call_code(c, kLuaGC, {L, 3, 0}) + 256, 560, 768);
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
        } else if (status == 0) {
            lua_gc_if_grown(c, L, kb);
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
            lua_gc_if_grown(c, L, call_code(c, kLuaGC, {L, 3, 0}));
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

// load_persistant_dataB (0x24D9D0 -> 0x13C58) calls 0x12908 with no arguments.
// It loads the eleven teams (0x123AC), wheels and cones. Keep the rest of B at boot.
static bool cars_pending = false;
bool boot_car_models_hook(PPUContext& c) {
#ifdef __EMSCRIPTEN__   // (F1CE_BROWSER_DATA is defined for fs.cpp only, src/wasm/data.cmake: the hook never fired)
    if ((u32)c.lr == 0x13CEC) {
        fprintf(stderr, "[cars] deferred\n");
        cars_pending = true;
        return true;
    }
#endif
    return false;
}

// run_game_mode (also called by career and season) just opened the loading screen,
// or Garage.activate needs a 3D car for team/driver selection before any race.
void load_car_models_probe(PPUContext& c) {
    if (!cars_pending) return;
    cars_pending = false;
    fprintf(stderr, "[cars] begin\n");
    call_code(c, 0x12908, {});
    fprintf(stderr, "[cars] end\n");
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
    else if (name == "F1CE_BOOT_TURBO_END") { frontend_turbo_end("at the start screen"); value = true; }
    else if (name == "F1CE_BOOT_TURBO_END_MENU") { frontend_turbo_end("by a menu"); value = true; }
    else if (name == "F1CE_KB_ON") { host::kb_set_typing(true); value = true; }
    else if (name == "F1CE_KB_OFF") { host::kb_set_typing(false); value = false; }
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
    } else if (name == "F1CE_UI_SYNC") {
        // the page's online-name state for the Main Menu dash, re-sent only when it changed (as F1CE_ROOMS_SYNC)
        static u32 s_last_gen = 0;
        static u32 s_last_L = 0;
        const u32 gen = host::ui_gen();
        if (gen != s_last_gen || L != s_last_L) {
            s_last_gen = gen;
            s_last_L = L;
            std::string esc;
            for (char ch : host::ui_data()) {
                if (ch == '\\' || ch == '"') { esc += '\\'; esc += ch; }
                else if (ch == '\n') esc += "\\n";
                else if (ch != '\r') esc += ch;
            }
            run_lua(c, L, "xmove(\"F1CE_UI_RAW\", \"" + esc + "\")", "ui_sync");
        }
        value = true;
    } else if (name == "F1CE_ONLINE_IMAGE") {
        value = g_online_image;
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
    const u32 L = (u32)c.r[3];
    // "[ui] " lines are the Main Menu dash's messages to the page (index.html watch): always on, the rest on request
    if (!g_print && !g_log && !g_auto_mode) {
        const u32 s = (u32)call_code(c, kLuaToString, {L, 1});
        if (!s || gstr(s, 5) != "[ui] ") return false;
        fprintf(stderr, "%s\n", gstr(s, 256).c_str());
        c.r[3] = 0;
        return true;
    }
    const int n = (int)(s32)call_code(c, kLuaGetTop, {L});
    std::string line;
    for (int i = 1; i <= n; i++) {
        const u32 s = (u32)call_code(c, kLuaToString, {L, (u64)i});
        if (i > 1) line += '\t';
        line += s ? gstr(s, 2048) : "?";
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line.rfind("[qa] ", 0) == 0 || line.rfind("[ui] ", 0) == 0) fprintf(stderr, "%s\n", line.c_str());   // tools/qa.mjs, index.html
    else if (g_print) LOG_I("lua: %s", line.c_str());
    c.r[3] = 0;
    return true;
}
