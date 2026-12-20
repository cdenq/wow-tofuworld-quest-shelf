-- TofuQuestShelf: the quest shelf of mod-tofu-quest-shelf (Tofu Worldview) beside the quest log.
--
-- The server keeps the shelf. It whispers it to this client as hidden addon messages with the prefix "TofuShelf":
-- "B" (begin), one "Q^<id>^<level>^<complete 0|1>^<zone>^<title>^<progress>" per shelved quest (longest shelved
-- first), then "E^<auto unshelve 0|1>^<shelve when full 0|1>^<count>^<max, 0 none>^<module on 0|1>". This addon sends
-- ".shelf ..." commands on the core's addon command channel (prefix "AzerothCore", opcode "i", a 4-character counter,
-- whispered to yourself), as TofuSetup's JambaGold.lua does. The server's chat lines say what happened.
--
-- The panel docks to the right of the open quest log: Carbonite's quest window when Carbonite is loaded and its
-- window is open, else the stock QuestLogFrame. With Carbonite, its quest list's right-click menu also gets "Shelve".
-- A "Quest Shelf (n)" toggle button on the quest log's right edge shows or hides the panel. The panel opens by itself
-- whenever the shelf gains a quest (the 26th accepted quest shelves one) and closes by itself when the shelf is empty.
-- Nothing shows while the server module is off (the E line's last field is 0).
-- Accepting a quest with a full log first sends ".shelf room"; the server shelves one quest and answers "R^1" (a slot
-- is free) or "R^0" (none could go), and the accept follows once the client's log shows the free slot.

local CMD_PREFIX = "AzerothCore"
local SHELF_PREFIX = "TofuShelf"
local ROWS = 9
local ROW_HEIGHT = 38

local shelf = {}          -- { id, level, complete, zone, title, progress }
local incoming = nil      -- the shelf being received (between B and E)
local settings = { autoUnshelve = true, autoShelve = true, max = 0, on = true, known = false }
local counter = 0
local host = nil          -- the frame the panel is docked to
local lastCount = nil     -- shelf size at the previous sync (nil before the first)

local function say(msg)
  DEFAULT_CHAT_FRAME:AddMessage("|cff33ccffQuest Shelf:|r " .. msg)
end

local function send(command)
  counter = (counter % 9999) + 1
  SendAddonMessage(CMD_PREFIX, string.format("i%04d%s", counter, command), "WHISPER", UnitName("player"))
end

local function split(text)
  local out = {}
  for field in string.gmatch(text .. "^", "([^%^]*)%^") do
    out[#out + 1] = field
  end
  return out
end

-- The quest id of a quest log entry (nil for a header).
local function logQuestId(index)
  if not index or index < 1 then return nil end
  local _, _, _, _, isHeader = GetQuestLogTitle(index)
  if isHeader then return nil end
  local link = GetQuestLink(index)
  return link and tonumber(string.match(link, "quest:(%d+)"))
end

local function selectedQuestId()
  return logQuestId(GetQuestLogSelection())
end

local function logIsFull()
  local _, quests = GetNumQuestLogEntries()
  return (quests or 0) >= (MAX_QUESTS or 25)
end

-- Panel ----------------------------------------------------------------------------------------------------------------

local panel = CreateFrame("Frame", "TofuQuestShelfFrame", UIParent)
panel:SetWidth(340)
panel:SetHeight(110 + ROWS * ROW_HEIGHT)
panel:SetFrameStrata("HIGH")
panel:SetToplevel(true)
panel:EnableMouse(true)
panel:SetBackdrop({
  bgFile = "Interface\\DialogFrame\\UI-DialogBox-Background",
  edgeFile = "Interface\\DialogFrame\\UI-DialogBox-Border",
  tile = true, tileSize = 32, edgeSize = 24,
  insets = { left = 6, right = 6, top = 6, bottom = 6 },
})
panel:Hide()

local title = panel:CreateFontString(nil, "OVERLAY", "GameFontNormal")
title:SetPoint("TOPLEFT", 14, -14)
title:SetText("Quest Shelf")

local close = CreateFrame("Button", nil, panel, "UIPanelCloseButton")
close:SetPoint("TOPRIGHT", -2, -2)

local shelveButton = CreateFrame("Button", "TofuQuestShelfShelveButton", panel, "UIPanelButtonTemplate")
shelveButton:SetWidth(150)
shelveButton:SetHeight(22)
shelveButton:SetPoint("TOPLEFT", 12, -34)
shelveButton:SetText("Shelve selected quest")

local autoCheck = CreateFrame("CheckButton", "TofuQuestShelfAutoCheck", panel, "UICheckButtonTemplate")
autoCheck:SetWidth(24)
autoCheck:SetHeight(24)
autoCheck:SetPoint("TOPLEFT", 12, -58)
_G[autoCheck:GetName() .. "Text"]:SetText("Bring quests back when there is space")

local overflowCheck = CreateFrame("CheckButton", "TofuQuestShelfOverflowCheck", panel, "UICheckButtonTemplate")
overflowCheck:SetWidth(24)
overflowCheck:SetHeight(24)
overflowCheck:SetPoint("TOPLEFT", 12, -80)
_G[overflowCheck:GetName() .. "Text"]:SetText("Shelve a quest when the log is full")

local empty = panel:CreateFontString(nil, "OVERLAY", "GameFontDisable")
empty:SetPoint("TOP", 0, -130)
empty:SetText("Your quest shelf is empty.")

local scroll = CreateFrame("ScrollFrame", "TofuQuestShelfScroll", panel, "FauxScrollFrameTemplate")
scroll:SetPoint("TOPLEFT", 10, -106)
scroll:SetPoint("BOTTOMRIGHT", -32, 12)

local rows = {}
local update -- forward

local function confirmDrop(entry)
  StaticPopupDialogs["TOFU_QUEST_SHELF_DROP"] = {
    text = "Drop \"%s\" from your quest shelf? Its progress is lost, as if you abandoned it.",
    button1 = YES, button2 = NO,
    OnAccept = function(self, data) send("shelf drop " .. data) end,
    timeout = 0, whileDead = 1, hideOnEscape = 1,
  }
  local dialog = StaticPopup_Show("TOFU_QUEST_SHELF_DROP", entry.title)
  if dialog then dialog.data = entry.id end
end

for i = 1, ROWS do
  local row = CreateFrame("Button", nil, panel)
  row:SetHeight(ROW_HEIGHT)
  row:SetPoint("TOPLEFT", 12, -106 - (i - 1) * ROW_HEIGHT)
  row:SetPoint("RIGHT", scroll, "RIGHT", 0, 0)
  row:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")

  row.name = row:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
  row.name:SetPoint("TOPLEFT", 2, -4)
  row.name:SetPoint("RIGHT", row, "RIGHT", -128, 0)
  row.name:SetJustifyH("LEFT")

  row.info = row:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
  row.info:SetPoint("TOPLEFT", row.name, "BOTTOMLEFT", 0, -3)
  row.info:SetPoint("RIGHT", row, "RIGHT", -128, 0)
  row.info:SetJustifyH("LEFT")

  local function button(label, x, tip, onClick)
    local b = CreateFrame("Button", nil, row, "UIPanelButtonTemplate")
    b:SetWidth(42)
    b:SetHeight(20)
    b:SetPoint("RIGHT", row, "RIGHT", x, 0)
    b:SetText(label)
    b:SetScript("OnEnter", function(self)
      GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
      GameTooltip:SetText(tip, 1, 1, 1, 1, true)
      GameTooltip:Show()
    end)
    b:SetScript("OnLeave", function() GameTooltip:Hide() end)
    b:SetScript("OnClick", function() if row.entry then onClick(row.entry) end end)
    return b
  end

  row.take = button("Take", -86, "Put this quest back in your quest log, with its progress.", function(entry)
    if logIsFull() then
      say("your quest log is full: select a quest in your log and press Swap.")
      return
    end
    send("shelf take " .. entry.id)
  end)
  row.swap = button("Swap", -43, "Trade places with the quest selected in your quest log.", function(entry)
    local logId = selectedQuestId()
    if not logId then
      say("select a quest in your quest log first.")
      return
    end
    send("shelf swap " .. entry.id .. " " .. logId)
  end)
  row.drop = button("Drop", 0, "Remove this quest from the shelf for good (it is abandoned).", confirmDrop)

  row:SetScript("OnEnter", function(self)
    if not self.entry then return end
    GameTooltip:SetOwner(self, "ANCHOR_LEFT")
    GameTooltip:SetHyperlink("quest:" .. self.entry.id .. ":" .. self.entry.level)
    GameTooltip:Show()
  end)
  row:SetScript("OnLeave", function() GameTooltip:Hide() end)
  row:SetScript("OnClick", function(self)
    if self.entry and IsModifiedClick("CHATLINK") then
      ChatEdit_InsertLink(string.format("|cffffff00|Hquest:%d:%d|h[%s]|h|r", self.entry.id, self.entry.level, self.entry.title))
    end
  end)
  rows[i] = row
end

-- The "Quest Shelf (n)" toggle button on the docked quest log's right edge.
local tab = CreateFrame("Button", "TofuQuestShelfTab", UIParent, "UIPanelButtonTemplate")
tab:SetWidth(120)
tab:SetHeight(22)
tab:SetFrameStrata("HIGH")
tab:Hide()
tab:SetScript("OnEnter", function(self)
  GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
  GameTooltip:SetText("Quest Shelf", 1, 1, 1)
  GameTooltip:AddLine("Show or hide your quest shelf. It opens by itself when a quest goes onto it.", nil, nil, nil, true)
  GameTooltip:Show()
end)
tab:SetScript("OnLeave", function() GameTooltip:Hide() end)

local function tabText()
  tab:SetText((panel:IsShown() and "Hide" or "Show") .. " Shelf (" .. #shelf .. ")")
  title:SetText(settings.max > 0 and string.format("Quest Shelf (%d of %d)", #shelf, settings.max) or string.format("Quest Shelf (%d)", #shelf))
end

update = function()
  local offset = FauxScrollFrame_GetOffset(scroll)
  for i = 1, ROWS do
    local row = rows[i]
    local entry = shelf[i + offset]
    row.entry = entry
    if entry then
      local color = entry.complete and "|cff40ff40" or "|cffffd200"
      row.name:SetText(string.format("%s[%d] %s%s|r", color, entry.level, entry.title, entry.complete and " (complete)" or ""))
      local info = entry.zone ~= "" and entry.zone or ""
      if entry.progress ~= "" then
        info = info ~= "" and (info .. "  -  " .. entry.progress) or entry.progress
      end
      row.info:SetText(info)
      row:Show()
    else
      row:Hide()
    end
  end
  FauxScrollFrame_Update(scroll, #shelf, ROWS, ROW_HEIGHT)
  if #shelf == 0 then empty:Show() else empty:Hide() end
  autoCheck:SetChecked(settings.autoUnshelve)
  overflowCheck:SetChecked(settings.autoShelve)
  tabText()
end

scroll:SetScript("OnVerticalScroll", function(self, offset)
  FauxScrollFrame_OnVerticalScroll(self, offset, ROW_HEIGHT, update)
end)

shelveButton:SetScript("OnClick", function()
  local id = selectedQuestId()
  if not id then
    say("select a quest in your quest log first.")
    return
  end
  send("shelf add " .. id)
end)

autoCheck:SetScript("OnClick", function(self)
  send("shelf auto " .. (self:GetChecked() and "on" or "off"))
end)

overflowCheck:SetScript("OnClick", function(self)
  send("shelf overflow " .. (self:GetChecked() and "on" or "off"))
end)

-- Docking --------------------------------------------------------------------------------------------------------------

local function setOpen(open)
  TofuQuestShelfDB = TofuQuestShelfDB or {}
  TofuQuestShelfDB.open = open and true or false
  if open and host and settings.on then
    panel:Show()
  else
    panel:Hide()
  end
  tabText()
end

local function dock(frame)
  if not frame then return end
  host = frame
  if not settings.on then
    tab:Hide()
    panel:Hide()
    return
  end
  tab:ClearAllPoints()
  tab:SetPoint("TOPLEFT", frame, "TOPRIGHT", 0, -12)
  tab:Show()
  panel:ClearAllPoints()
  panel:SetPoint("TOPLEFT", tab, "BOTTOMLEFT", 0, -2)
  setOpen(TofuQuestShelfDB and TofuQuestShelfDB.open)
end

local function undock(frame)
  if host ~= frame then return end
  host = nil
  tab:Hide()
  panel:Hide()
end

tab:SetScript("OnClick", function()
  setOpen(not panel:IsShown())
end)

close:SetScript("OnClick", function()
  setOpen(false)
end)

local function hookHost(frame)
  if not frame or frame.tofuQuestShelfHooked then return end
  frame.tofuQuestShelfHooked = true
  frame:HookScript("OnShow", function(self) dock(self) end)
  frame:HookScript("OnHide", function(self) undock(self) end)
  if frame:IsShown() then dock(frame) end
end

-- Carbonite 3.34: its quest list window (Nx.Que.Lis, created by Nx.Que.Lis:Ope) and its right-click menu.
local function hookCarbonite()
  local Nx = _G.Nx
  if type(Nx) ~= "table" or type(Nx.Que) ~= "table" or type(Nx.Que.Lis) ~= "table" then return false end
  local list = Nx.Que.Lis
  local function extend(self)
    if self.tofuQuestShelfMenu then return end
    if self.Men and self.Men.AdI1 and self.MI1 then
      local item = self.Men:AdI1(0, "Shelve (Quest Shelf)", function(lis)
        local value = lis and lis.Lis and lis.Lis:IGD()
        local id = value and bit.rshift(value, 16)
        if id and id > 0 then
          send("shelf add " .. id)
        else
          say("pick a quest in the list first.")
        end
      end, self)
      tinsert(self.MI1, item)
      self.tofuQuestShelfMenu = true
    end
    if self.Win1 and self.Win1.Frm then
      hookHost(self.Win1.Frm)
    end
  end
  if list.Win1 then extend(list) end
  if type(list.Ope) == "function" then
    hooksecurefunc(list, "Ope", extend)
  end
  return true
end

-- Accept with a full log ----------------------------------------------------------------------------------------------
-- The client refuses an accept by itself while its log holds 25 quests and never sends it, so the server cannot shelve
-- on its own. AcceptQuest (quest giver window) and ConfirmAcceptQuest (a quest a party member shared or started) are
-- held: ".shelf room" asks the server to shelve one quest; on "R^1" the accept goes through as soon as the client's
-- log shows the free slot (the slot change arrives with the next world update, after the addon whisper).

local pending = nil       -- { fn = original accept, stage = "room"|"slot", left = seconds }
local ROOM_TIMEOUT = 3
local SLOT_TIMEOUT = 3

local waiter = CreateFrame("Frame")
waiter:Hide()
waiter:SetScript("OnUpdate", function(self, elapsed)
  if not pending then self:Hide() return end
  pending.left = pending.left - elapsed
  if pending.stage == "slot" and not logIsFull() then
    local fn = pending.fn
    pending = nil
    self:Hide()
    fn()
  elseif pending.left <= 0 then
    if pending.stage == "room" then
      say("the server did not answer, so the quest was not accepted. Try again.")
    else
      say("the quest went to your shelf, but your log did not update in time. Click Accept again.")
    end
    pending = nil
    self:Hide()
  end
end)

local function holdAccept(original)
  return function(...)
    if pending or not (settings.known and settings.on and settings.autoShelve) or not logIsFull() then
      return original(...)
    end
    pending = { fn = original, stage = "room", left = ROOM_TIMEOUT }
    waiter:Show()
    send("shelf room")
  end
end

local function roomAnswer(ok)
  if not pending or pending.stage ~= "room" then return end
  if ok then
    pending.stage = "slot"
    pending.left = SLOT_TIMEOUT
  else
    pending = nil
    waiter:Hide()
  end
end

AcceptQuest = holdAccept(AcceptQuest)
ConfirmAcceptQuest = holdAccept(ConfirmAcceptQuest)

-- Messages -------------------------------------------------------------------------------------------------------------

local events = CreateFrame("Frame")
events:RegisterEvent("CHAT_MSG_ADDON")
events:RegisterEvent("PLAYER_ENTERING_WORLD")
events:RegisterEvent("ADDON_LOADED")
events:SetScript("OnEvent", function(self, event, arg1, arg2, _, sender)
  if event == "CHAT_MSG_ADDON" then
    if arg1 ~= SHELF_PREFIX or sender ~= UnitName("player") then return end
    local f = split(arg2 or "")
    if f[1] == "R" then
      roomAnswer(f[2] == "1")
    elseif f[1] == "B" then
      incoming = {}
    elseif f[1] == "Q" and incoming then
      incoming[#incoming + 1] = {
        id = tonumber(f[2]) or 0, level = tonumber(f[3]) or 0, complete = f[4] == "1",
        zone = f[5] or "", title = f[6] or "", progress = f[7] or "",
      }
    elseif f[1] == "E" then
      shelf = incoming or shelf
      incoming = nil
      settings.autoUnshelve = f[2] == "1"
      settings.autoShelve = f[3] == "1"
      settings.max = tonumber(f[5]) or 0
      settings.on = f[6] ~= "0"
      settings.known = true
      local count = #shelf
      if not settings.on then
        tab:Hide()
        panel:Hide()
      else
        if host then dock(host) end
        if count == 0 then
          setOpen(false)
        elseif lastCount == nil or count > lastCount then
          setOpen(true)
        end
        update()
      end
      lastCount = count
    end
  elseif event == "ADDON_LOADED" then
    if arg1 == "Carbonite" then hookCarbonite() end
  elseif event == "PLAYER_ENTERING_WORLD" then
    self:UnregisterEvent("PLAYER_ENTERING_WORLD")
    TofuQuestShelfDB = TofuQuestShelfDB or { open = false }
    hookHost(QuestLogFrame)
    hookCarbonite()
    send("shelf sync")
  end
end)

SLASH_TOFUQUESTSHELF1 = "/shelf"
SLASH_TOFUQUESTSHELF2 = "/qshelf"
SlashCmdList["TOFUQUESTSHELF"] = function(msg)
  msg = string.lower(msg or "")
  if msg == "sync" then
    send("shelf sync")
    return
  end
  if settings.known and not settings.on then
    say("the quest shelf is off on this server.")
    return
  end
  if not host then
    ToggleFrame(QuestLogFrame)
  end
  setOpen(true)
  update()
end
