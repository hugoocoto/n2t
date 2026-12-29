return function(s)
    local lines={"-- "..s.banner,"local p = {", '    MAGIC = "'..s.magic..'",'}
    local function emit(line) lines[#lines+1]=line end
    for _,c in ipairs(s.constants) do emit("    "..c[1].." = "..c[2]..",") end
    for _,e in ipairs(s.enums) do
        emit(('    [%q] = {'):format(e.name))
        for _,item in ipairs(e.entries) do emit("        "..item.name.." = "..item.opcode..",") end
        emit("    },")
    end
    emit("}\nlocal records = {")
    for _,r in ipairs(s.records) do
        local fields={}
        for _,f in ipairs(r.fields) do fields[#fields+1]=f[1]..":"..f[2] end
        local code = r.op and (r.draw and "p.draw_opcode." or "p.opcode.")..r.op or "nil"
        emit(('    [%q] = {%s, %s, "%s"},'):format(r.name,code,tostring(r.draw or false),table.concat(fields," ")))
    end
    emit("}\n")
    return {["n2t_proto.lua"]=table.concat(lines,"\n")..s.template("codec.lua")}
end
