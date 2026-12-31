-- Only for the automatic test on Windows: writes what the engine sees to the log.
local function Log(...)
	local t = {}
	for i = 1, select("#", ...) do t[i] = tostring((select(i, ...))) end
	Trace("WINTEST "..table.concat(t, " | "))
end
local x, y
local function Once()
	for _, a in ipairs(DesktopLink.ListArchives()) do
			local path = DesktopLink.GetArchivePath(a.name)
			local files = FILEMAN:ListZip(path) or {}
			Log("archive", a.name, a.size, DesktopLink.GetArchiveSite(a.name), #files, files[1] and FILEMAN:ReadFromZip(path, files[1]))
		end
		Log("refused", DesktopLink.OpenWebPage("https://example.com/"), DesktopLink.OpenWebPage("file:///C:/"), DesktopLink.OpenWebPage("https://github.com/\" x"))
end
return Def.ActorFrame{
	InitCommand=function(self)
		self:SetUpdateFunction(function()
			if Once then local f = Once; Once = nil; f() end
			local nx, ny = math.floor(INPUTFILTER:GetMouseX()), math.floor(INPUTFILTER:GetMouseY())
			if nx ~= x or ny ~= y then x, y = nx, ny; Log("mouse", x, y) end
		end)
	end,
}
