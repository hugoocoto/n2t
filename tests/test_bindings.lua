local p = require("protocol.n2t_proto")
local function rejects(fn,...)
    assert(not pcall(fn,...),"invalid input accepted")
end
do
    local getenv,popen,unix=os.getenv,io.popen,package.loaded["socket.unix"]
    local connected,owned,root=nil,true,"/tmp"
    os.getenv=function(key) if key=="XDG_RUNTIME_DIR" then return root end end
    io.popen=function(cmd)
        local line=cmd=="id -u" and "1000" or cmd=="uname -s" and "Darwin"
            or cmd:match("^cd %-P") and root
            or cmd:match("^find '([^']+)'")
        if cmd:find("-type d -user 1000 -perm 0700",1,true) and line~="/run/user/1000" then line=nil end
        if cmd:find("-type s -user 1000",1,true) and not owned then line=nil end
        return {read=function() return line end,close=function() return true end}
    end
    package.loaded["socket.unix"]={stream=function()
        return {connect=function(_,path) connected=path; return true end}
    end}
    local function discovery_error()
        local ok,err=pcall(p.connect_unix)
        assert(not ok and err:find("XDG_RUNTIME_DIR") and err:find("0700") and err:find("connect_unix"))
    end
    discovery_error()
    root=nil
    discovery_error()
    p.connect_unix("/trusted/explicit.sock")
    assert(connected=="/trusted/explicit.sock")
    connected=nil
    root,owned="/run/user/1000",false
    rejects(p.connect_unix)
    assert(not connected)
    owned=true
    p.connect_unix()
    assert(connected=="/run/user/1000/n2t.sock")
    os.getenv,io.popen,package.loaded["socket.unix"]=getenv,popen,unix
end
local header = p.pack("header",4,0x101,0,9)
assert(header=="\4\0\0\0\1\1\0\0\9\0\0\0")
assert(p.unpack("header",header).target_id==9)
rejects(p.unpack,"header",header:sub(1,-2))
rejects(p.pack,"header",0,1,3,0)
rejects(p.pack,"header",p.MAX_PAYLOAD_LEN+1,1,0,0)
rejects(p.pack,"hello",42,1,0,0,1,"bad magic")
rejects(p.unpack,"session_list","extra")
rejects(p.unpack,"text_input","\1\0\0\0\xff")
rejects(p.unpack,"text_input","\xff\xff\xff\xff")
rejects(p.unpack_from,"cell","",0)
local text=p.pack("text_input","é\0")
assert(p.unpack("text_input",text).text=="é\0")
local data=p.pack("draw_clear",0x12345678)..p.pack("draw_clip_pop")
local clear,offset,name=p.unpack_from("draw",data)
assert(clear.color==0x12345678 and offset==11 and name=="draw_clear")
local _,nextpos,op=p.unpack_from("draw",data,offset)
assert(nextpos==#data+1 and op=="draw_clip_pop")
rejects(p.unpack,"draw_clear",data)
rejects(p.unpack,"draw","\9\0\5"..data:sub(4,11))
rejects(p.unpack,"draw","\9\0\3"..data:sub(4,10))
local out
local fake=p.client({send=function(_,s) out=s; return #s end})
fake:send("frame_commit",13,99)
local h=p.unpack_from("header",out)
assert(h.target_id==13 and h.flags==p.flag.END_OF_FRAME and h.payload_len==8)
rejects(fake.send_flags,fake,"ping",0,p.flag.HAS_FD,1)
rejects(fake.send_flags,fake,"ping",0,p.flag.END_OF_FRAME,1)
rejects(fake.send,fake,"gpu_link",13,1)
rejects(fake.send,fake,"gpu_retired",13,1)
fake.max_payload_len=7
rejects(fake.send,fake,"ping",0,1)

local function stream(data)
    return p.client({
        receive=function(_,n)
            if #data<n then return nil,"closed",data end
            local chunk=data:sub(1,n)
            data=data:sub(n+1)
            return chunk
        end,
        send=function(sock,s)
            sock.first=sock.first or s
            return #s
        end
    })
end
local function frame(op,flags,body,target)
    return p.pack("header",#body,op,flags,target or 0)..body
end
local function receive(data) return stream(data):recv() end
assert(receive("")==nil)
rejects(receive,header:sub(1,-2))
local kind,commit=receive(out)
assert(kind=="frame_commit" and commit.sequence==99)
rejects(receive,frame(p.opcode.FRAME_COMMIT,0,p.pack("frame_commit",99),13))
rejects(receive,frame(p.opcode.PING,p.flag.END_OF_FRAME,p.pack("ping",1)))
rejects(receive,frame(p.opcode.GPU_LINK,0,p.pack("gpu_link",1),13))
rejects(receive,frame(p.opcode.GPU_READY,0,p.pack("gpu_ready",1),13))
rejects(receive,frame(p.opcode.GPU_RETIRED,0,p.pack("gpu_retired",1),13))
rejects(receive,frame(p.opcode.SHM_DAMAGE,0,p.pack("shm_damage",1,0,0,1,1,1),13))
rejects(receive,frame(p.opcode.SHM_RELEASE,0,p.pack("shm_release",1),13))
fake.max_payload_len=p.MAX_PAYLOAD_LEN
for _,flag in ipairs({p.flag.COMPRESSED_LZ4,p.flag.COMPRESSED_ZSTD,p.flag.ZSTD_PREFIX}) do
    rejects(fake.send_flags,fake,"draw_list",13,flag,data)
    rejects(receive,frame(p.opcode.DRAW_LIST,flag,p.pack("draw_list",data),13))
end

local c,r=p.cap,p.client_role
local function handshake(caps,limit,role,minor,reply_role,offer,invalid,extra)
    role=role or r.VIEWER
    local ack=p.pack("hello_ack",p.MAGIC_U32,p.VERSION_MAJOR,minor or p.VERSION_MINOR,caps,reply_role or role,1)
    local client=stream(frame(p.opcode.HELLO_ACK,0,ack)..
        frame(p.opcode.CAPABILITIES,0,p.pack("capabilities",caps,limit))..(extra or ""))
    if invalid then
        return rejects(client.handshake,client,role,offer or caps,"test")
    end
    client:handshake(role,offer or caps,"test")
    assert(client.caps==caps and client.max_payload_len==limit)
    return p.unpack("hello",client.sock.first:sub(p.HEADER_SIZE+1)),client
end
local function reject_handshake(caps,limit,role,minor,reply_role,offer)
    handshake(caps,limit,role,minor,reply_role,offer,true)
end
local raw=c.DRAW_LIST|c.RASTER_TILE
local levels=string.pack("<I4",65)..("\0"):rep(780)
local function no_send(client,...)
    client.sock.first=nil
    rejects(client.send,client,...)
    assert(not client.sock.first)
end
do
    local _,client=handshake(0,1024,r.PLUGIN)
    for _,args in ipairs({
        {"raster_tile",1,0,0,1,1,p.pixel_format.RGBA8,4,"rgba"},
        {"event_subscribe",1,"test"}, {"event_unsubscribe",1,"test"},
        {"event_publish",1,"test","message"}
    }) do
        client.sock.first=nil
        client:send(table.unpack(args))
        assert(receive(client.sock.first)==args[1])
    end
    client.sock.first=nil
    client:send("raster_tile",1,0,0,1,1,p.pixel_format.RGB8,3,"rgb")
    rejects(receive,client.sock.first)
    local _,viewer=handshake(c.RGB8_REPLAY|c.REMOTE_REPLAY|c.RASTER_TILE,1024,r.VIEWER,2,
        nil,nil,false,client.sock.first)
    assert(viewer:recv()=="raster_tile")
    local _,manager=handshake(c.DESKTOP_LAYOUT,65536,r.PLUGIN)
    local activity=("a"):rep(16).."\2"
    no_send(manager,"event_publish",1,"term.activity.ack",activity)
    local update=frame(p.opcode.EVENT_PUBLISH,0,p.pack("event_publish","term.activity",activity),1)
    local _,watching=handshake(c.DESKTOP_LAYOUT|c.SESSION_LIST|c.SESSION_WATCH|c.PUBSUB,65536,r.PLUGIN,
        2,nil,nil,false,update)
    assert(watching:recv()=="event_publish")
    for _,name in ipairs({"event_subscribe","event_unsubscribe"}) do
        no_send(manager,name,1,"test")
        no_send(watching,name,1,"test")
    end
    no_send(watching,"event_publish",1,"test",activity)
    no_send(watching,"event_publish",0,"term.activity.ack",activity)
    no_send(watching,"event_publish",1,"term.activity.ack","short")
    watching:send("event_publish",1,"term.activity.ack",activity)
    local _,mixed=handshake(c.TERM_AUTOMATION|c.SESSION_LIST|c.PUBSUB,1024,r.PLUGIN)
    no_send(mixed,"event_publish",1,"term.activity","\1")
    for _,broker in ipairs({0,c.PUBSUB}) do
        local _,ordinary=handshake(raw|c.COMPOSE|c.SHARING|c.VISIBILITY|c.INPUT_CONTEXT|broker,1024,r.PLUGIN)
        local _,observer=handshake(c.SESSION_LIST|broker,1024)
        local _,admin=handshake(c.TERM_AUTOMATION|broker,1024,r.ADMIN)
        local _,output=handshake(c.DESKTOP_OUTPUT|raw|c.COMPOSE|broker,65536)
        local _,producer=handshake(c.TERM_AUTOMATION|broker,1024,r.PLUGIN,2,nil,nil,false,watching.sock.first)
        for _,peer in ipairs({observer,admin,output,producer}) do
            no_send(peer,"event_subscribe",1,"test")
            no_send(peer,"event_unsubscribe",1,"test")
            no_send(peer,"event_publish",1,"test","message")
        end
        ordinary:send("event_subscribe",1,"test")
        ordinary:send("event_unsubscribe",1,"test")
        ordinary:send("event_publish",1,"test","message")
        no_send(admin,"event_publish",1,"term.activity","\1")
        if broker==0 then
            no_send(producer,"event_publish",1,"term.activity","\1")
        else
            no_send(producer,"event_publish",1,"term.activity","\5")
            producer:send("event_publish",1,"cwd.changed","test")
            producer:send("event_publish",1,"term.activity","\1")
            assert(producer:recv()=="event_publish")
        end
    end
end
do
    local launch=c.SESSION_VIEW|c.SESSION_LAUNCH
    local _,client=handshake(launch,1024,r.ADMIN)
    local _,manager=handshake(launch|c.SESSION_MANAGE,1024,r.ADMIN)
    local _,history=handshake(c.SESSION_VIEW|c.SESSION_HISTORY,1024,r.VIEWER)
    local _,both=handshake(launch|c.SESSION_MANAGE|c.SESSION_HISTORY,1024,r.ADMIN)
    local function start(mode)
        return "session_launch",0,1,1,"term","test","","/",80,24,1,mode,0
    end
    local uuid=("a"):rep(6).."\x40a\x80"..("a"):rep(7)
    local function release(reason,save)
        return "session_release",0,2,1,uuid,("b"):rep(24),reason,save,save==1 and "prefix" or "",0
    end
    client:send(start(p.view_mode.WRITER))
    no_send(client,start(p.view_mode.NONE))
    manager.sock.first=nil
    manager:send(start(p.view_mode.NONE))
    local _,incoming=handshake(manager.caps,1024,r.ADMIN,2,nil,nil,false,manager.sock.first)
    rejects(incoming.recv,incoming)
    local close,detach=p.release_reason.CLOSE,p.release_reason.DETACH
    client:send(release(close,0))
    no_send(client,release(close,1))
    no_send(client,release(detach,0))
    history:send(release(close,1))
    manager:send(release(detach,0))
    no_send(history,release(detach,1))
    no_send(manager,release(detach,1))
    both:send(release(detach,1))
end
do
    local s,ctrl=p.scroll,p.modifier.CTRL
    local desktop=c.DESKTOP_OUTPUT|raw|c.COMPOSE
    local _,plain=handshake(desktop,65536)
    local _,extended=handshake(desktop|c.SCROLL_GESTURES|c.KEYMAP,65536)
    local function nested(kind,body) return "desktop_input",0,1,1,kind,body end
    local a=p.pointer_action
    local function pointer(action,button,x,y)
        return nested(p.opcode.POINTER_EVENT,p.pack("pointer_event",x or 1,y or 2,button,action,0))
    end
    no_send(plain,pointer(a.MOVE,1))
    no_send(plain,pointer(a.ENTER,1))
    no_send(plain,pointer(a.LEAVE,1))
    no_send(plain,pointer(a.PRESS,0))
    no_send(plain,pointer(a.RELEASE,33))
    no_send(plain,pointer(a.LEAVE+1,0))
    no_send(plain,pointer(a.MOVE,0,1e100))
    no_send(plain,pointer(a.MOVE,0,1,0/0))
    plain:send(pointer(a.MOVE,0))
    plain:send(pointer(a.PRESS,1))
    plain:send(pointer(a.RELEASE,32))
    local map=p.pack("keymap",levels)
    no_send(plain,nested(p.opcode.KEYMAP,map))
    extended:send(nested(p.opcode.KEYMAP,map))
    no_send(extended,nested(p.opcode.KEYMAP,p.pack("keymap",("\0"):rep(784))))
    plain:send(nested(p.opcode.TEXT_EDITING,p.pack("text_editing","a",0,1)))
    no_send(extended,nested(p.opcode.KEY_EVENT,p.pack("key_event",4,s.FINGER,1)))
    no_send(extended,nested(p.opcode.PING,p.pack("ping",1)))
    local op=p.opcode.SCROLL_EVENT
    local wheel=p.pack("desktop_scroll",2,3,0,1,ctrl)
    plain:send(nested(op,wheel))
    no_send(extended,nested(op,wheel:sub(2)))
    no_send(extended,nested(op,p.pack("desktop_scroll",math.huge,3,0,1,0)))
    local incoming=frame(p.opcode.DESKTOP_INPUT,0,p.pack("desktop_input",1,1,op,wheel))
    local _,output=handshake(desktop,65536,r.VIEWER,2,nil,nil,false,incoming)
    rejects(output.recv,output)
    local function scroll(valid,caps,dx,dy,mods)
        local body=p.pack("scroll_event",dx,dy,mods)
        local _,owner=handshake(caps,1024,r.PLUGIN,2,nil,nil,false,frame(op,0,body,1))
        local _,writer=handshake(caps,1024)
        local client=caps==0 and plain or extended
        local positioned=p.pack("desktop_scroll",2,3,dx,dy,mods)
        if valid then
            writer:send("scroll_event",1,dx,dy,mods)
            client:send(nested(op,positioned))
            assert(owner:recv()=="scroll_event")
        else
            no_send(writer,"scroll_event",1,dx,dy,mods)
            no_send(client,nested(op,positioned))
            rejects(owner.recv,owner)
        end
    end
    scroll(true,0,1,-1,15)
    scroll(true,0,0,0,0)
    scroll(false,0,0,1,s.FINGER)
    local gestures=c.SCROLL_GESTURES
    scroll(true,gestures,1,0,s.FINGER)
    scroll(true,gestures,0,0,s.FINGER|s.STOP_Y)
    scroll(true,gestures,0,0,ctrl|s.PINCH_BEGIN)
    scroll(true,gestures,0,-1,ctrl|s.PINCH_UPDATE)
    scroll(false,gestures,0,0,s.FINGER)
    scroll(false,gestures,0,1,s.STOP_X)
    scroll(false,gestures,0,1,ctrl|s.PINCH_END)
    scroll(false,gestures,0,1,s.PINCH_UPDATE)
    scroll(false,gestures,1,0,ctrl|s.PINCH_UPDATE)
    scroll(false,gestures,0,1,0x8000)
    scroll(false,gestures,1e100,1,0)
    scroll(false,gestures,0,0/0,s.FINGER)
end
local unsupported=c.LZ4|c.ZSTD|c.DRAW_ZSTD|c.ZSTD_PREFIX|c.SHM|c.SHM_REPLAY|c.GPU_LINK|c.GPU_REPAIR
assert(handshake(raw,1024,r.VIEWER,2,r.VIEWER,raw|unsupported).caps==raw)
reject_handshake(raw|c.ZSTD|c.DRAW_ZSTD,1024)
reject_handshake(0,10,r.VIEWER,2,r.SPECTATOR)
reject_handshake(c.SESSION_WATCH,256)
local watch=c.SESSION_LIST|c.SESSION_WATCH|c.TERM_AUTOMATION
local row=p.pack("managed_info",1,("a"):rep(16),"test","term",0,0,0,0,0,1)
local exited=frame(p.opcode.SESSION_EVENT,0,p.pack("session_event",1,1,p.session_change.EXITED,
    p.end_reason.APP_EXIT,row..p.pack("term_exit",0,0)))
local _,watcher=handshake(watch,256,r.ADMIN,2,nil,nil,false,exited)
assert(watcher:recv()=="session_event")
local _,legacy=handshake(watch & ~c.TERM_AUTOMATION,256,r.ADMIN,2,nil,nil,false,exited)
rejects(legacy.recv,legacy)
rejects(watcher.send,watcher,"session_capture",0,1,1,("a"):rep(16),1,0)
local _,admin=handshake(c.TERM_AUTOMATION|c.SESSION_VIEW,256,r.ADMIN)
admin:send("session_capture",0,1,1,("a"):rep(16),1,0)
local _,plain=handshake(0,1024,r.PLUGIN,2,nil,nil,false,
    frame(p.opcode.TERM_EXIT,0,p.pack("term_exit",0,0),1))
rejects(plain.send,plain,"term_exit",1,0,0)
rejects(plain.recv,plain)
local _,keys=handshake(0,1024,r.PLUGIN,2,nil,nil,false,frame(p.opcode.KEYMAP,0,p.pack("keymap",levels),1))
rejects(keys.recv,keys)
rejects(keys.send,keys,"keymap",1,levels)
local video=c.H264|c.REMOTE_REPLAY|c.RASTER_TILE
local packet=p.pack("h264_frame",99,0,8,8,"packet")
local start=frame(p.opcode.H264_FRAME,0,packet,13)
local function video_client(data,caps)
    local _,client=handshake(caps or video,1024,r.VIEWER,2,nil,nil,false,data)
    return client
end
for _,client in ipairs({video_client(start,0),video_client(frame(p.opcode.H264_FRAME,0,packet)),
    video_client(frame(p.opcode.H264_FAILED,0,p.pack("h264_failed",99,8,8),13))}) do
    rejects(client.recv,client)
end
local good=video_client(start..out)
assert(good:recv()=="h264_frame" and good:recv()=="frame_commit" and good:recv()==nil)
good:send("h264_failed",13,99,8,8)
rejects(good.send,good,"h264_frame",13,99,0,8,8,"packet")
rejects(good.send,good,"h264_failed",0,99,8,8)
for _,tail in ipairs({"",frame(p.opcode.PING,0,p.pack("ping",1)),
    frame(p.opcode.FRAME_COMMIT,p.flag.END_OF_FRAME,p.pack("frame_commit",98),13),
    frame(p.opcode.FRAME_COMMIT,p.flag.END_OF_FRAME,p.pack("frame_commit",99),14)}) do
    local client=video_client(start..tail)
    assert(client:recv()=="h264_frame")
    rejects(client.recv,client)
end
reject_handshake(watch,256,r.ADMIN,1)
for _,role in ipairs({r.VIEWER,r.SPECTATOR}) do
    local excluded=c.CATALOG|c.SESSION_MANAGE|c.SESSION_LAUNCH|c.TERM_AUTOMATION
    assert(handshake(raw,1024,role,2,role,raw|excluded).caps==raw)
    for _,cap in ipairs({c.CATALOG,c.SESSION_MANAGE,c.SESSION_LAUNCH,c.TERM_AUTOMATION}) do
        reject_handshake(cap|c.SESSION_VIEW,256,role)
    end
end
reject_handshake(c.SESSION_LAUNCH,256,r.ADMIN)
reject_handshake(c.SESSION_LIST,256,r.VIEWER,0)
reject_handshake(c.VISIBILITY,256,r.PLUGIN,1)
reject_handshake(c.VISIBILITY,256,r.VIEWER)
reject_handshake(c.DESKTOP_OUTPUT,65536)
reject_handshake(c.H264,1024,r.VIEWER,2,r.VIEWER,c.H264|c.REMOTE_REPLAY|c.RASTER_TILE)
for _,case in ipairs({
    {0,10}, {c.INPUT_CONTEXT,14,r.PLUGIN}, {c.POINTER_SOURCE,21},
    {c.SESSION_WATCH|c.SESSION_LIST,256}, {c.KEYMAP,788},
    {c.DESKTOP_LAYOUT,65536,r.PLUGIN}, {c.DESKTOP_OUTPUT|raw|c.COMPOSE,65536,r.SPECTATOR}
}) do
    local caps,limit,role=table.unpack(case)
    reject_handshake(caps,limit-1,role)
    handshake(caps,limit,role)
end
print("Lua records, framing and invalid inputs passed")
