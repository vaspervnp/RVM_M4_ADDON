-- M4 Board (WiFi / microSD expansion by Duke) for Retro Virtual Machine 2.x, Amstrad CPC 464/664/6128.
--
-- RVM loads this file because a machine (.rvm) lists it as a device:
--   devices : {
--     { class : 'rvm.machine.amstradcpc.devices.misc.m4',
--       sd : 'G:\\Amstrad\\M4\\sd',          -- optional: SD card folder (default: m4\sd next to this file
--                                             -- on Windows, ~/M4 Board/sd on Linux)
--       rom : 'G:\\path\\M4ROM.ROM',          -- optional: M4 ROM (default: m4/M4ROM.ROM next to this file)
--       romSlot : 6,                          -- optional: upper ROM number (default 6)
--       log : 'G:\\Amstrad\\M4\\m4.log',      -- optional: trace M4 commands to a file
--       wifi : true, netName : 'CPC',          -- optional: WiFi on/off (uses the PC's internet), netbios name
--       ssid : 'MyWifi', pw : 'secret' }       -- optional: as set with |NETSET (reported by |NETSTAT)
--   }
-- The SD folder and WiFi settings can also be changed from the M4 options panel (SD card icon
-- on the right of the emulator toolbar). The hardware is emulated natively in m4/m4rvm.dll
-- (Windows) or m4/m4rvm.so (Linux).

local ffi = require 'ffi'
local h = require 'h'
local device = require 'rvm.device'

local CLASS = 'rvm.machine.amstradcpc.devices.misc.m4'

local WIN = ffi.os == 'Windows'
local SEP = WIN and '\\' or '/'
local here = debug.getinfo(1, 'S').source:gsub('^@', ''):match('^(.*[/\\])') or ('.' .. SEP)
local base = here .. 'm4' .. SEP

ffi.cdef [[
  typedef struct { int z80, bank, bankD, gate, romSel, reset, mapper, outF, tag; } rvmM4Offsets;
  void* m4Create(const char* rom, const char* sd, int slot, const char* log, char* err, int errLen);
  int m4Attach(void* ctx, void* machine, const rvmM4Offsets* o);
  unsigned int m4Commands(void* ctx);
  int m4GetState(void* ctx, unsigned char* buf, int len);
  void m4SetState(void* ctx, const unsigned char* buf, int len);
  int m4GetCwd(void* ctx, char* buf, int len);
  void m4SetCwd(void* ctx, const char* cwd);
  int m4SetSd(void* ctx, const char* sd);
  void m4SetNet(void* ctx, int on, const char* name, const char* ssid, const char* pw);
  unsigned int m4GetNet(void* ctx, int* on, char* name, char* ssid, char* pw);
]]

local STATE_SIZE = 0x4000

local lib = ffi.load(base .. (WIN and 'm4rvm.dll' or 'm4rvm.so'))

-- Struct offsets. The CPC 464/664/6128 machine structs share the same layout up to these
-- fields, so ask LuaJIT for them; fall back to values read from RVM 2.x if a type is missing.
local function off(ct, field, fallback)
  local ok, v = pcall(ffi.offsetof, ct, field)
  return (ok and v) or fallback
end
local offsets = ffi.new('rvmM4Offsets', {
  z80 = off('amstradCPC464', 'z80', 0x98),
  bank = off('amstradCPC464', 'bank', 0xE8),
  bankD = off('amstradCPC464', 'bankD', 0x118),
  gate = off('amstradCPC464', 'gateArray', 0x273),
  romSel = off('amstradCPC464', 'romSelect', 0x278),
  reset = off('rvmMachine', 'reset', 0x10),
  mapper = off('rvmMachine', 'mapper', 0x48),
  outF = off('z80', 'outF', 0x68),
  tag = off('z80', 'tag', 0xA8),
})

local M = device:derive(CLASS)
M.icon = 'rvm_devices_sd'
M.slot = 'm4'
M.name = 'M4 Board'

local function message(self, text)
  print('[M4] ' .. text)
  local c = self.controller
  if c and c.message then pcall(c.message, c, { text = text }) end
end

-- Default SD card: next to the addon on Windows; on Linux the addon sits in a system folder,
-- so the card goes in the user's home
local defaultSd = WIN and (base .. 'sd') or ((os.getenv('HOME') or '.') .. '/M4 Board/sd')
local function sdFolder(self) return self.sd or defaultSd end

-- Push the WiFi settings to the board
local function applyNet(self)
  if self.ctx then lib.m4SetNet(self.ctx, self.wifi and 1 or 0, self.netName or '', self.ssid or '', self.pw or '') end
end

-- Pick up settings the CPC changed with |NETSET or C_WIFIPOW
local function readNet(self)
  if not self.ctx then return end
  local on = ffi.new('int[1]')
  local name, ssid, pw = ffi.new('char[16]'), ffi.new('char[33]'), ffi.new('char[65]')
  lib.m4GetNet(self.ctx, on, name, ssid, pw)
  self.wifi = on[0] ~= 0
  self.netName, self.ssid, self.pw = ffi.string(name), ffi.string(ssid), ffi.string(pw)
end

-- Options panel, opened from the M4's toolbar icon like RVM's X-Mem and Dandanator panels:
-- the SD card folder, and the WiFi settings
local Panel
do
  local okUI, err = pcall(function()
    local color = require 'h.color'
    local layer = require 'ne.view.layer'
    local label = require 'ne.view.label'
    local okBox, textEdit = pcall(require, 'ne.view.textEdit.box') -- text box with a background
    if not okBox then textEdit = require 'ne.view.textEdit' end
    local switch = require 'ne.view.switch'
    local view = require 'ne.view'
    local theme = require 'rvm.theme'

    Panel = layer:derive('rvm.layers.panels.device.m4')

    local function text(t, x, y, size, col)
      return label:new { left = x, top = y, h = size + 4, size = size, text = t, textColor = color:new(col or '#ccc') }
    end
    local function edit(x, y, w, value)
      return textEdit:new { left = x, top = y, w = w, h = 30, size = 20, text = value or '', align = 'none',
        squareCaret = false, textColor = color:new('#fb0') }
    end

    function Panel.instances:init(a)
      h.combine(self, a)
      Panel.base.instances.init(self, a)
      local dev = self.device
      -- RVM shrinks the emulator screen into the panel's placeHolder (right side); options on the left
      self.placeHolder = view:new { left = 580, right = 10, top = 60, bottom = 10 }

      self.sdTitle = text('SD card folder', 10, 60, 22)
      self.sdPath = text(sdFolder(dev), 10, 90, 18, '#fb0')
      self.sdButton = theme:button('normal', { left = 10, top = 120, w = 200, h = 30, title = 'Change folder...' })
      self.sdButton.click = function()
        local win = self:getWindow()
        if not (win and win.selectFolderPanel) then return end
        win:selectFolderPanel(function(path)
          if type(path) ~= 'string' or path == '' then return end
          if WIN then path = path:gsub('/', '\\') end
          if dev.ctx and lib.m4SetSd(dev.ctx, path) == 0 then
            message(dev, 'M4 Board: cannot use folder ' .. path)
            return
          end
          dev.sd = path
          self:updateData()
        end)
      end

      self.wifiTitle = text('WiFi', 10, 175, 22)
      self.wifiSwitch = switch:new { left = 10, top = 205, w = 300, h = 34, onText = 'WiFi On', offText = 'WiFi Off',
        state = dev.wifi and true or false }
      self.wifiSwitch.click = function()
        dev.wifi = not dev.wifi
        applyNet(dev)
      end
      self.nameLabel = text('Name', 10, 260, 20)
      self.nameEdit = edit(130, 255, 260, dev.netName)
      self.ssidLabel = text('SSID', 10, 300, 20)
      self.ssidEdit = edit(130, 295, 260, dev.ssid)
      self.pwLabel = text('Password', 10, 340, 20)
      self.pwEdit = edit(130, 335, 260, dev.pw)
      self.applyButton = theme:button('normal', { left = 410, top = 335, w = 120, h = 30, title = 'Apply' })
      self.applyButton.click = function() self:applyNet() end
      self.note = text('With WiFi on, the M4 uses this PC\'s internet connection', 10, 385, 16, '#888')
      self.note2 = text('(|HTTPGET, |NETSTAT). |NETSET on the CPC also changes these settings.', 10, 407, 16, '#888')

      self:add(self.placeHolder, self.note2, self.sdTitle, self.sdPath, self.sdButton, self.wifiTitle, self.wifiSwitch,
        self.nameLabel, self.nameEdit, self.ssidLabel, self.ssidEdit, self.pwLabel, self.pwEdit,
        self.applyButton, self.note)
      return self
    end

    function Panel.instances:applyNet()
      local dev = self.device
      dev.netName = tostring(self.nameEdit.text or ''):upper():sub(1, 15)
      dev.ssid = tostring(self.ssidEdit.text or ''):sub(1, 32)
      dev.pw = tostring(self.pwEdit.text or ''):sub(1, 64)
      applyNet(dev)
      self:updateData()
    end

    function Panel.instances:updateData()
      local dev = self.device
      readNet(dev)
      self.sdPath:setText(sdFolder(dev))
      self.wifiSwitch:setState(dev.wifi and true or false)
      self.nameEdit:setText(dev.netName or '')
      self.ssidEdit:setText(dev.ssid or '')
      self.pwEdit:setText(dev.pw or '')
    end
  end)
  if not okUI then
    print('[M4] options panel unavailable: ' .. tostring(err))
    Panel = nil
  end
end

function M.instances:init(a)
  h.combine(self, a)
  M.base.instances.init(self, a)
  self.name = 'M4 Board'
  if self.wifi == nil then self.wifi = true end
  self.netName = self.netName or 'CPC'
  -- toolbar icon that opens the options panel, built like RVM's CPC Dandanator cartridge icon
  local c = self.controller
  if Panel and c and c.addMediaButton then
    local ok, err = pcall(function()
      local color = require 'h.color'
      local icon = require 'ne.view.icon'
      local args = { align = 'none', normal = '#bbb', w = 20, size = 26, tooltip = 'M4 Board', toolx = -35,
        toolDuration = 2, h = 36, icon = 'mini-sd', distance = 0.05 }
      args.over = color.papayaWhip and color.papayaWhip() or nil
      self.button = icon:new(args)
      self.panel = Panel:new { left = 0, right = 0, top = 0, bottom = 0, device = self, controller = c }
      self.button.click = function()
        local ok2, e2 = xpcall(function()
          self.panel:updateData()
          c:transition(self.panel)
        end, debug.traceback)
        if not ok2 then print('[M4] ' .. tostring(e2)) end
      end
      c:addMediaButton(self.button, 'm4', function(ctl) ctl:transition(self.panel) end)
    end)
    if not ok then print('[M4] options button unavailable: ' .. tostring(err)) end
  end
  return self
end

function M.instances:remove()
  if self.button and self.controller and self.controller.removeMediaButton then
    pcall(self.controller.removeMediaButton, self.controller, self.button, 'm4')
  end
  local b = M.base.instances.remove
  if b then return b(self) end
end

-- A machine with an M4 is saved under a wrapper class (rvm.machine.amstradcpc.m4.cpc6128, ...).
-- The wrapper module (lua\rvm\machine\amstradcpc\m4\*.lua) loads this file and returns RVM's
-- stock class, so RVM loads this addon at startup and the M4 is in the add-device menu.
-- Only the class written to the .rvm changes: in memory the machine keeps its stock class name,
-- which RVM's SNA and state loaders check.
local STOCK = '^rvm%.machine%.amstradcpc%.(cpc[%w%.]+)$'
local WRAP = 'rvm.machine.amstradcpc.m4.'

local function hasM4(machine)
  for _, d in ipairs(machine.devices or {}) do
    if d._class == M then return true end
  end
  return false
end

local function wrapSave(machine)
  if rawget(machine, '__m4SaveWrapped') then return end
  local orig = machine.saveMachine
  if type(orig) ~= 'function' then return end
  rawset(machine, '__m4SaveWrapped', true)
  rawset(machine, 'saveMachine', function(m, ...)
    local t = orig(m, ...)
    if type(t) == 'table' and type(t.class) == 'string' then
      local stock = t.class:match(STOCK)
      if stock and hasM4(m) then t.class = WRAP .. stock end
    end
    return t
  end)
end

-- Add "Expansions > M4 Board" to the CPC 464/664/6128 add-device menu (one list shared by the three)
local function register()
  local ok, cpc = pcall(require, 'rvm.machine.amstradcpc.cpc464')
  if not ok or type(cpc) ~= 'table' or not cpc.instances or not cpc.instances.devicesAvailable then return end
  local ok2, list = pcall(cpc.instances.devicesAvailable, nil)
  if not ok2 or type(list) ~= 'table' then return end
  local cat
  for _, c in ipairs(list) do
    for _, d in ipairs(c.childs or {}) do
      if d.class == M then return end
    end
    if c.name == 'Expansions' then cat = c end
  end
  if not cat then
    cat = { name = 'Expansions', image = 'rvm_devices_sdhc', childs = {} }
    table.insert(list, cat)
  end
  table.insert(cat.childs, { name = 'M4 Board', class = M })
end
register()

function M.instances:configure(machine)
  local class = tostring(machine._className or machine.class or '')
  if class:find('plus') or class:find('gx4000') then
    message(self, 'M4 Board: only the CPC 464/664/6128 are supported')
    return
  end
  wrapSave(machine)
  if not self.ctx then
    local err = ffi.new('char[512]')
    local ctx = lib.m4Create(self.rom or (base .. 'M4ROM.ROM'), sdFolder(self),
      tonumber(self.romSlot) or 6, self.log or '', err, 512)
    if ctx == nil then
      message(self, 'M4 Board: ' .. ffi.string(err))
      return
    end
    self.ctx = ctx
    -- restore the board state saved with RVM's snapshot (see save below)
    if type(self.state) == 'string' and #self.state == STATE_SIZE * 2 then
      local buf = ffi.new('unsigned char[?]', STATE_SIZE)
      for i = 0, STATE_SIZE - 1 do
        buf[i] = tonumber(self.state:sub(i * 2 + 1, i * 2 + 2), 16) or 0
      end
      lib.m4SetState(ctx, buf, STATE_SIZE)
    end
    if type(self.cwd) == 'string' then lib.m4SetCwd(ctx, self.cwd) end
    applyNet(self)
  end
  if lib.m4Attach(self.ctx, machine.handle, offsets) == 0 then
    message(self, 'M4 Board: could not attach to the machine')
  end
end

function M.instances:save()
  local t = M.base.instances.save(self)
  t.sd, t.rom, t.romSlot, t.log = self.sd, self.rom, self.romSlot, self.log
  readNet(self)
  t.wifi, t.netName, t.ssid, t.pw = self.wifi and true or false, self.netName, self.ssid, self.pw
  if self.ctx then
    local buf = ffi.new('unsigned char[?]', STATE_SIZE)
    if lib.m4GetState(self.ctx, buf, STATE_SIZE) == STATE_SIZE then
      local hex = {}
      for i = 0, STATE_SIZE - 1 do hex[i + 1] = string.format('%02X', buf[i]) end
      t.state = table.concat(hex)
    end
    local cwd = ffi.new('char[1024]')
    lib.m4GetCwd(self.ctx, cwd, 1024)
    t.cwd = ffi.string(cwd)
  else
    t.state, t.cwd = self.state, self.cwd
  end
  return t
end

return M
