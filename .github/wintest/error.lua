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

-- Unpack every archive that was found, then download a real one from the internet and unpack that too.
local co = coroutine.create(function()
	local function wait(f, limit) local t = GetTimeSinceStart(); while not f() and GetTimeSinceStart() - t < limit do coroutine.yield() end end
	local function Unzip(path, target)
		local started = FILEMAN:StartUnzip(path, target, 0)
		wait(function() return not (FILEMAN:GetUnzipStatus()) end, 30)
		local _, done, total, ok = FILEMAN:GetUnzipStatus()
		Log("unzip", path, started, ok, done, total, #FILEMAN:GetDirListing(target.."/"))
	end
	for i, a in ipairs(DesktopLink.ListArchives()) do Unzip(DesktopLink.GetArchivePath(a.name), "/Songs/Test "..i) end
	local answer
	NETWORK:HttpRequest{ url="https://codeload.github.com/JoseVarelaP/SM5-Cityscape/zip/refs/heads/master", downloadFile="web.zip", onResponse=function(r) answer = r end }
	wait(function() return answer end, 40)
	Log("web", answer and answer.statusCode, answer and answer.error, FILEMAN:GetFileSizeBytes("/Downloads/web.zip"), #(FILEMAN:ListZip("/Downloads/web.zip") or {}) > 50)
	Unzip("/Downloads/web.zip", "/Themes/Web")
	Log("song", SongFetch.Start("http://127.0.0.1:8123/pack.zip", "Second 曲", "Nobody", "/Songs/One song"))
	wait(function() return SongFetch.GetStatus() ~= "running" end, 40)
	Log("song", SongFetch.GetStatus())
	Log("finished")
end)

local watched
return Def.ActorFrame{
	InitCommand=function(self)
		self:SetUpdateFunction(function()
			if Once then local f = Once; Once = nil; f() end
			if coroutine.status(co) ~= "dead" then local ok, e = coroutine.resume(co); if not ok then Log("broken", e) end end
			local screen = SCREENMAN:GetTopScreen()
			if screen and screen ~= watched then
				watched = screen
				screen:AddInputCallback(function(event)
					if event.DeviceInput.is_mouse and event.type == "InputEventType_FirstPress" then Log("pressed", event.DeviceInput.button) end
				end)
			end
			local nx, ny = math.floor(INPUTFILTER:GetMouseX()), math.floor(INPUTFILTER:GetMouseY())
			if nx ~= x or ny ~= y then x, y = nx, ny; Log("mouse", x, y) end
		end)
	end,
}
