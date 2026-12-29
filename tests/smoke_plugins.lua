local p=dofile("tests/smoke_common.lua")
local socket=require("socket")
local path=tmp.."/test.sock"

local function quote(s) return "'"..s:gsub("'", "'\\''").."'" end

local function frame(v,expected)
    local found=false
    while true do
        local kind,m,id=receive(v)
        if kind==expected then found=true end
        if kind=="frame_commit" then
            v:send("frame_ack",id,m.sequence,1)
            assert(found,"missing "..expected)
            return id
        end
    end
end

local function draws(data,fn)
    local pos=1
    while pos<=#data do
        local op,nextpos,name=p.unpack_from("draw",data,pos)
        fn(name,op)
        pos=nextpos
    end
end

-- Split draw lists accumulate until commit. Keep the last credit outstanding.
local function cells(v,deadline)
    local grid={}
    while true do
        assert(socket.gettime()<deadline,"timed out waiting for frame commit")
        local kind,m,id=receive(v)
        if kind=="draw_list" then
            draws(m.commands,function(name,op)
                if name=="draw_clear" then grid={}
                elseif name=="draw_cell_grid_delta" then
                    local pos=1
                    while pos<=#op.cells do
                        local cell,nextpos=p.unpack_from("cell",op.cells,pos)
                        grid[cell.row*65536+cell.col]=cell.grapheme
                        pos=nextpos
                    end
                end
            end)
        elseif kind=="frame_commit" then return id,m.sequence,grid end
    end
end

local function row(grid,y,width)
    local text={}
    for x=0,width-1 do text[x+1]=grid[y*65536+x] or " " end
    return (table.concat(text):gsub(" +$",""))
end

local function editor(v,id)
    local deadline=socket.gettime()+5
    v:send("text_input",id,"ihello")
    while true do
        local target,seq,grid=cells(v,deadline)
        assert(target==id)
        v:send("frame_ack",id,seq,1)
        if row(grid,0,5)=="hello" then
            local count=0
            for _ in pairs(grid) do count=count+1 end
            assert(count==40*12,"edited frame lost unchanged cells")
            return
        end
    end
end

local function screen(v,lines,replay)
    local deadline=socket.gettime()+5
    repeat
        local target,seq,grid=cells(v,deadline)
        local match=true
        for i,text in ipairs(lines) do
            local actual=row(grid,i-1,40)
            if actual~=text then
                assert(not replay,"reattached frame lost "..text..", got "..actual)
                match=false
            end
        end
        if match then return target,seq end
        v:send("frame_ack",target,seq,1)
    until socket.gettime()>=deadline
    error("missing terminal rows "..table.concat(lines,"/"))
end

local function terminal(v,session)
    local lines={"READY"}
    local surface,ready=screen(v,lines)
    local function enter(client,text)
        for char in text:gmatch(".") do client:send("text_input",surface,char) end
        client:send("key_event",surface,40,0,p.key_action.PRESS)
        client:send("key_event",surface,40,0,p.key_action.RELEASE)
    end
    -- More than one input batch while the only frame credit is held.
    local burst=("0123456789abcdef"):rep(10)
    enter(v,burst)
    local log=tmp.."/received"
    until_true(5,function() return (read(log) or ""):match("\n$") end)
    assert(read(log)==burst.."\n")
    v:send("frame_ack",surface,ready,1)
    lines[2]="1:"..#burst
    local id,first=screen(v,lines)
    assert(id==surface and first>ready)
    v:send("session_detach",session)
    v:send("ping",0,42)
    local kind,msg=receive(v)
    assert(kind=="pong" and msg.nonce==42)
    v:send("session_attach",session,0)
    local restored
    id,restored=screen(v,lines,true)
    assert(id==surface and restored>=first)
    v:send("frame_ack",surface,restored,1)
    enter(v,"again")
    lines[3]="2:5"
    local second
    id,second=screen(v,lines)
    assert(id==surface and second>restored and read(log)==burst.."\nagain\n")
    v:close()

    -- Wait until the sole remaining client is the terminal before scrolling.
    local fresh=viewer(path,p.cap.DRAW_LIST,"reconnect")
    until_true(5,function()
        fresh:send("session_list")
        local k,reply=receive(fresh)
        assert(k=="session_list_reply")
        local pos=1
        while pos<=#reply.sessions do
            local info,nextpos=p.unpack_from("session_info",reply.sessions,pos)
            if info.session_id==session then return info.clients==1 end
            pos=nextpos
        end
        error("terminal session vanished")
    end)
    write(tmp.."/resume","")
    until_true(5,function() return read(tmp.."/printed") end)
    fresh:send("session_attach",session,0)
    lines={}
    for i=4,12 do table.insert(lines,"offline-"..i) end
    lines[10]=""
    local recovered
    id,recovered=screen(fresh,lines)
    assert(id==surface and recovered>second)
    fresh:send("frame_ack",id,recovered,1)
    enter(fresh,"back")
    table.remove(lines,1)
    lines[9],lines[10]="3:4",""
    local final
    id,final=screen(fresh,lines)
    assert(id==surface and final>recovered and read(log)==burst.."\nagain\nback\n")
    fresh:send("frame_ack",id,final,1)
    fresh:close()
end

local function board_frame(v,lines,peer)
    local count,present=0,false
    while true do
        local kind,m,id=receive(v)
        if kind=="cursor_presence" and m.client_id==peer and m.visible~=0 then present=true end
        if kind=="draw_list" then
            draws(m.commands,function(name,op)
                if name~="draw_line" then return end
                count=count+1
                local line=assert(lines[count])
                assert(op.x1==line[1] and op.y1==line[2] and op.x2==line[3] and op.y2==line[4])
            end)
        elseif kind=="frame_commit" then
            v:send("frame_ack",id,m.sequence,1)
            assert(count==#lines and (not peer or present),"missing stroke or peer cursor")
            return
        end
    end
end

local function board(a,session,id)
    local b=viewer(path,p.cap.DRAW_LIST,"second")
    b:send("session_attach",session,0)
    local lines={}
    board_frame(b,lines)
    for _,step in ipairs{{a,10,10},{b,90,90},{a,20,10},{b,80,90}} do
        local v,x,y=table.unpack(step)
        local press=x==y
        v:send("pointer_event",id,x,y,press and 1 or 0,press and p.pointer_action.PRESS or p.pointer_action.MOVE,0)
        lines[#lines+1]={y,y,x,y}
        for _,client in ipairs{a,b} do board_frame(client,lines,client~=v and v.client_id or nil) end
    end
    b:close()
    a:send("pointer_event",id,30,10,1,p.pointer_action.RELEASE,0)
    lines[#lines+1]={20,10,30,10}
    board_frame(a,lines)
end

local function content(v,surface,board_id)
    local expected=board_id and "compose_embed" or "raster_tile"
    local target
    local deadline=socket.gettime()+5
    repeat
        local kind,m,id=receive(v)
        if kind==expected then
            assert(not surface or id==surface,"prompt changed surface")
            if board_id then assert(m.child_id==board_id) end
            target=id
        elseif kind=="frame_commit" then
            v:send("frame_ack",id,m.sequence,1)
            if id==target then return end
            assert(surface or id==board_id,"direct launch missing "..expected)
        end
    until socket.gettime()>=deadline
    error("missing "..expected)
end

local function exercise(name,expected,...)
    local v=viewer(path,p.cap.DRAW_LIST|p.cap.RASTER_TILE|p.cap.LZ4|p.cap.ZSTD,"smoke")
    v:send("session_create",0,0,name.."-"..expected)
    local kind,m=receive(v)
    assert(kind=="session_create")
    local session=m.session_id
    local exe = name=="lua" and "examples/demo/demo_lua.lua" or build.."/n2t-"..name
    local args={...}
    local input,fixture,board_id
    if name=="layout" then
        fixture=spawn(build.."/n2t-board","--connect","unix://"..path,"--session",session)
        board_id=frame(v,"draw_list")
        input="(leaf "..board_id..")"
        if expected~="prompt" then args={"--spec",input} end
    elseif expected=="prompt" then
        input=(...)
        args={}
    end
    local child=spawn(exe,"--connect","unix://"..path,"--session",session,table.unpack(args))
    if name=="term" then terminal(v,session)
    elseif expected=="prompt" or board_id then
        local id
        if expected=="prompt" then
            id=frame(v,"draw_list")
            assert(id~=board_id)
            local bad=board_id and "(leaf 99999)" or input..".missing"
            v:send("text_input",id,bad)
            assert(frame(v,"draw_list")==id) -- Drain the edit redraw before submitting.
            v:send("key_event",id,40,0,p.key_action.PRESS)
            assert(frame(v,"draw_list")==id,"expected prompt after failed "..name.." submission")
            v:send("key_event",id,0x18,p.modifier.CTRL,p.key_action.PRESS) -- Ctrl+U
            v:send("text_input",id,input)
            v:send("key_event",id,40,0,p.key_action.PRESS)
        end
        content(v,id,board_id)
        v:close()
    else
        local id=frame(v,expected)
        if name=="nvim" then editor(v,id)
        elseif name=="files" then
            v:send("text_input",id,"/")
            frame(v,"draw_list")
            v:send("text_input",id,"prvw")
            frame(v,"draw_list")
            v:send("key_event",id,40,0,p.key_action.PRESS)
            frame(v,"raster_tile")
            v:send("key_event",id,42,0,p.key_action.PRESS)
            frame(v,"draw_list")
        elseif name=="board" then board(v,session,id)
        elseif name=="pdf" then
            -- The PDF sandbox grants read access only to the original inode.
            write((...),assert(read(build.."/docs/n2t-protocol.pdf")))
            frame(v,expected)
        elseif name=="lua" then
            v:send("pointer_event",id,10,10,1,p.pointer_action.PRESS,0)
            frame(v,"draw_list")
            v:send("key_event",id,40,0,p.key_action.PRESS)
            frame(v,"draw_list")
        end
        v:close()
    end
    finish(child)
    if fixture then finish(fixture) end
    print(name,expected,"passed")
end

local srv=server(path)
local shell=tmp.."/shell"
write(shell,[=[
#!/bin/sh
stty -echo || exit 1
printf 'READY\n'
n=0
while IFS= read -r line; do
    printf '%s\n' "$line" >> received
    n=$((n + 1))
    printf '%s:%s\n' "$n" "${#line}"
    if [ "$n" = 2 ]; then
        while [ ! -f resume ]; do sleep 0.01; done
        for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
            printf 'offline-%s\n' "$i" || exit 1
        done
        : > printed
    fi
done
]=])
assert(os.execute("chmod 700 -- "..quote(shell)))
exercise("term","draw_list","--shell",shell,"--cwd",tmp,"--width","400","--height","200","--cell-w","10","--cell-h","20")
local pdf=tmp.."/paper.pdf"
write(pdf,assert(read(build.."/docs/n2t-paper.pdf")))
exercise("pdf","prompt",pdf)
exercise("pdf","raster_tile",pdf)
local folder=tmp.."/files"
assert(os.execute("mkdir -p -- "..quote(folder.."/empty").." "..quote(folder.."/preview")))
local image=folder.."/preview/sample.ppm"
write(image,"P6\n1 1\n255\n\x11\x55\x77")
exercise("image","prompt",image)
exercise("image","raster_tile",image)
exercise("layout","prompt")
exercise("layout","compose_embed")
exercise("files","draw_list",folder)
exercise("board","draw_list")
exercise("lua","draw_list")
if os.execute("command -v nvim >/dev/null") then
    local clean=tmp.."/clean-editor"
    write(clean,'#!/bin/sh\nexec nvim --clean -i NONE "$@"\n')
    assert(os.execute("chmod 700 -- "..quote(clean)))
    exercise("nvim","draw_list","--nvim",clean,"--width","400","--height","240")
end
finish(srv)
