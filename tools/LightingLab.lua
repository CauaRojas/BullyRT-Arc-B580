-- BullyRT / room inspection. DSL 5, in-game only.
local destinations = {
    {"Main room",30,-727.83,36.16,-2.20},
    {"Computer room",30,-738.23,33.13,-2.20},
    {"Dragon Wing Comics",30,-724.65,14.65,0.16}
}
local shown, original, home = false, false, nil
local ev, lamps, profile = 0, 100, nil
local edits = {}
local function currentRoom()
    if AreaGetVisible()~=30 then return "outside" end
    local x,y,z=PlayerGetPosXYZ()
    if y>23 then return "room" end
    return "shop"
end
local message = "Free roam only  /  use a test save"
local function write(name, text)
    local f=OpenFile(name,"w")
    WriteFile(f,text)
    CloseFile(f)
end
local function publish()
    if original then write("room.live","0 100 end")
    else write("room.live",ev.." "..lamps.." end") end
end
local function selectRoom()
    local nextRoom=currentRoom()
    if nextRoom==profile then return end
    if profile then edits[profile]={ev,lamps} end
    profile=nextRoom
    original=false
    ev,lamps=0,100
    if profile=="outside" then publish() return end
    if edits[profile] then
        ev,lamps=edits[profile][1],edits[profile][2]
        publish()
        return
    end
    local ok,f=pcall(OpenFile,profile..".v86.preset","r")
    if not ok then f=nil end
    if f then
        local valid,s=pcall(ReadFile,f,13)
        CloseFile(f)
        local _,_,a,b=string.find(valid and s or "","^([%d%.%-%+]+) (%d+) end$")
        a,b=tonumber(a),tonumber(b)
        if a and b and a>=-6 and a<=1 and b>=0 and b<=200 then ev,lamps=a,b end
    end
    publish()
end
local function go(n)
    if not SystemIsReady() or AreaIsLoading() or GetCutsceneRunning()~=0 then
        message="Wait for player control"
        return
    end
    local d=destinations[n]
    if n==4 then d=home end
    if not d then message="Choose a destination first" return end
    if not home then
        local x,y,z=PlayerGetPosXYZ()
        home={"Return",AreaGetVisible(),x,y,z+0.1}
    end
    message="Travelling to "..d[1]
    AreaTransitionXYZ(d[2],d[3],d[4],d[5],true)
    if n==4 then home=nil end
    message="Arrived  /  "..d[1]
end
local function label(y,s,size,r,g,b)
    SetTextFont("Segoe UI")
    SetTextBold()
    SetTextScale(size)
    SetTextColor(r,g,b,255)
    SetTextPosition(0.80,y)
    DrawText(s)
end
local function draw()
    DrawRectangle(0.65,0.13,0.30,0.61,15,22,32,236)
    DrawRectangle(0.65,0.13,0.30,0.005,241,183,75,255)
    label(0.16,"BULLY RT     /     LIGHTING LAB",1.05,241,183,75)
    label(0.205,profile=="shop" and "Dragon Wing Comics" or "Nerd hideout",1.42,255,255,255)
    for i=1,3 do label(0.25+i*0.04,"F"..i.."     "..destinations[i][1],1.0,225,235,242) end
    label(0.41,"F4     Return to start",1.0,225,235,242)
    DrawRectangle(0.68,0.455,0.24,0.002,90,105,116,255)
    label(0.47,string.format("F7 / F8     Exposure   %+.2f EV",ev),1.05,255,221,156)
    label(0.51,"[ / ]     Lamp power   "..lamps.."%",1.0,255,221,156)
    local status="Choose a room"
    if profile=="shop" then status="Shop preview"
    elseif profile=="room" then status="Basement preview" end
    if original then status="Shared lighting" end
    label(0.56,"F5     "..status,1.0,126,228,199)
    label(0.61,"F10   Save     /     F6   Close",0.98,225,235,242)
    label(0.675,message,0.88,171,188,205)
end
local function action(k)
    if k==6 then shown=not shown
    elseif not shown then return
    elseif k<=4 then go(k)
    elseif profile=="outside" then message="Travel to the shop or basement first"
    elseif k==10 then
        write(profile..".v86.preset",string.format("%+.2f %03d end",ev,lamps))
        message=profile=="shop" and "Saved shop preset" or "Saved basement preset"
    else
        if k==5 then original=not original
        else
            original=false
            if k==7 then ev=math.max(-6,ev-0.25)
            elseif k==8 then ev=math.min(1,ev+0.25)
            elseif k==11 then lamps=math.max(0,lamps-10)
            elseif k==12 then lamps=math.min(200,lamps+10) end
        end
        publish()
        message="Local preview  /  F5 compares"
    end
end
function main()
    while not SystemIsReady() do Wait(0) end
    while true do
        selectRoom()
        if IsKeyBeingPressed("VK_F6") then action(6)
        elseif shown then
            for i=1,10 do
                if i~=6 and i~=9 and IsKeyBeingPressed("VK_F"..i) then action(i) end
            end
            if IsKeyBeingPressed("VK_OEM_4") then action(11) end
            if IsKeyBeingPressed("VK_OEM_6") then action(12) end
        end
        if shown then draw() end
        Wait(0)
    end
end
