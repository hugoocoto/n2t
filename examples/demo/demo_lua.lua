#!/usr/bin/env lua
-- Click or press a key to update the status card. Press q to quit.
local root=(arg[0]:match("^(.*[/])") or "./").."../../"
local p=dofile(root.."protocol/n2t_proto.lua")
local uri,session="unix://"
local i=1
while i<=#arg do
    local option,value=arg[i]:match("^(%-%-[^=]+)=(.*)$")
    if not option then option=arg[i]; i=i+1; value=arg[i] end
    if option=="--connect" then uri=assert(value)
    elseif option=="--session" then
        session=math.tointeger(assert(value))
        assert(session and session>0 and session<=0xffffffff,"invalid session ID")
    elseif option=="--help" then
        print("demo_lua.lua [--connect unix:///path|tcp://host:port] [--session ID]")
        return
    else error("unknown argument "..option) end
    i=i+1
end
local function dimension(name)
    local s=os.getenv("N2T_TERM_"..name) or ""
    local n=tonumber(s:match("^%d+$") or "")
    if n and n>0 and n<=65535 then return n end
end
local w,h=dimension("CELL_W"),dimension("CELL_H")
if not w or not h then
    local size=dimension("FONT_SIZE") or 0
    w,h=(size*15+14)//29,(size*37+14)//29
    if w==0 or h>65535 or 40.0*w*7*h>4096*4096 then w,h=10,20 end
end
local client
if uri=="unix://" then client=p.connect_unix()
elseif uri:match("^unix:///") then client=p.connect_unix(uri:sub(8))
else
    local host,port=uri:match("^tcp://([^/]+):(%d+)$")
    assert(host and tonumber(port)>0 and tonumber(port)<=65535,"expected unix:///path or tcp://host:port")
    client=p.connect_tcp((host:gsub("^%[(.*)%]$","%1")),tonumber(port))
end
local surface,seq=nil,0
local function paint(status)
    seq=seq+1
    local accent=seq%2==1 and 0x72e2bdff or 0xffaf80ff
    client:send("draw_list",surface,table.concat{
        p.pack("draw_clear",0x171c33ff),
        p.pack("draw_rounded_rect",2*w,h,36*w,5*h,w,0x303957ff),
        p.pack("draw_rounded_rect",4*w,2*h,w,h,w/2,accent),
        p.pack("draw_text_run",6*w,2*h,0,0,accent,"Lua online  /  "..seq),
        p.pack("draw_text_run",4*w,4*h,0,0,0xffffffff,status)
    })
    client:send("frame_commit",surface,seq)
end
client:handshake(p.client_role.PLUGIN,p.cap.DRAW_LIST,"Lua demo")
if session then
    client:send("session_attach",session,0)
    client:send("surface_create",session,0,40*w,7*h,1)
else client:send("session_create",0,0,"Lua demo") end
while true do
    local kind,msg=client:recv()
    if not kind then break
    elseif kind=="error" then error(msg.message~="" and msg.message or "server error "..msg.code.." on opcode "..msg.failed_opcode)
    elseif kind=="session_create" then client:send("surface_create",msg.session_id,0,40*w,7*h,1)
    elseif kind=="surface_create" then
        surface=msg.surface_id
        client:send("surface_title",surface,"Lua status")
        paint("Click or type  /  q quits")
    elseif kind=="text_input" and msg.text=="q" then break
    elseif kind=="key_event" and msg.action==p.key_action.PRESS then
        if msg.hid_usage==0x14 then break end
        paint("Key  /  HID "..msg.hid_usage)
    elseif kind=="pointer_event" and msg.action==p.pointer_action.PRESS then
        paint(("Click  /  %.0f, %.0f"):format(msg.x,msg.y))
    end
end
client:close()
