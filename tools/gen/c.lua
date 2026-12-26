local ctype = {u8="uint8_t",u16="uint16_t",u32="uint32_t",u64="uint64_t",
               i16="int16_t",i32="int32_t",f32="float",string="n2t_string",bytes="n2t_bytes"}

-- Reserve fixed bytes first so every variable field shares the remaining budget.
local function codec(s,r,encode,h,c)
    local name,fixed,draw = r.name,r.fixed,r.draw
    local slices = #r.slices>0
    local sig = encode and ("int n2t_encode_"..name.."(uint8_t *buf, size_t len, const n2t_"..name.." *msg)")
        or ("int n2t_decode_"..name.."(n2t_"..name.." *msg, const uint8_t *buf, size_t len)")
    h(sig..";")
    c(sig.."\n{")
    local function emit(line) c("    "..line) end
    if fixed==0 then
        emit("(void)buf;")
        emit("(void)len;")
        emit("if (!msg) return -EINVAL;")
        if not encode then emit("msg->unused = 0;") end
        emit("return 0;")
        c("}\n")
        return
    end
    emit("if (!msg || !buf) return -EINVAL;")
    if encode and slices then
        emit("size_t total = "..fixed..";")
        for _,k in ipairs(r.slices) do
            emit("if (msg->"..k..".len > N2T_MAX_PAYLOAD_LEN - total) return -EMSGSIZE;")
            emit("if (msg->"..k..".len && !msg->"..k..".data) return -EINVAL;")
            emit("total += msg->"..k..".len;")
        end
        emit("if (len < total) return -ENOBUFS;")
    else
        emit("if (len < "..fixed..") return -ENOBUFS;")
    end
    if not encode then
        emit("n2t_"..name.." tmp = {0};")
        if slices then emit("size_t total = "..fixed..";") end
    end
    if draw then
        if encode then
            emit("put_u16(buf, N2T_DRAW_"..r.op..");")
            emit("put_u32(buf + 2, (uint32_t)("..(slices and "total" or fixed).." - N2T_DRAW_HEADER_SIZE));")
        else
            emit("if (get_u16(buf) != N2T_DRAW_"..r.op..") return -EINVAL;")
            emit("uint32_t body = get_u32(buf + 2);")
            emit("if (body > N2T_MAX_PAYLOAD_LEN - N2T_DRAW_HEADER_SIZE) return -EMSGSIZE;")
            emit("if (body > len - N2T_DRAW_HEADER_SIZE) return -ENOBUFS;")
            emit("len = N2T_DRAW_HEADER_SIZE + body;")
            if fixed>6 then emit("if (len < "..fixed..") return -EINVAL;") end
        end
    end
    local function checks(obj)
        if name=="header" then
            emit("if ("..obj.."payload_len > N2T_MAX_PAYLOAD_LEN) return -EMSGSIZE;")
            emit("if (("..obj.."flags & N2T_FLAG_COMPRESSED_LZ4) &&")
            emit("    ("..obj.."flags & N2T_FLAG_COMPRESSED_ZSTD)) return -EINVAL;")
        elseif name=="draw_header" then
            emit("if ("..obj.."body_len > N2T_MAX_PAYLOAD_LEN - N2T_DRAW_HEADER_SIZE) return -EMSGSIZE;")
        elseif name=="hello" or name=="hello_ack" then
            emit("if ("..obj.."magic != N2T_MAGIC_U32) return -EINVAL;")
        end
    end
    if encode then checks("msg->") end
    if #r.fields>0 then emit("size_t pos = "..(draw and "N2T_DRAW_HEADER_SIZE;" or "0;")) end
    for _,field in ipairs(r.fields) do
        local k,t = field[1],field[2]
        local ref = (encode and "msg->" or "tmp.")..k
        if t=="bytes" or t=="string" then
            if encode then
                emit("put_u32(buf + pos, "..ref..".len);")
                emit("pos += 4;")
                emit("if ("..ref..".len) memcpy(buf + pos, "..ref..".data, "..ref..".len);")
            else
                emit(ref..".len = get_u32(buf + pos);")
                emit("pos += 4;")
                emit("if ("..ref..".len > N2T_MAX_PAYLOAD_LEN - total) return -EMSGSIZE;")
                emit("total += "..ref..".len;")
                emit("if (total > len) return -ENOBUFS;")
                local cast = t=="string" and "(const char *)" or ""
                emit(ref..".data = "..cast.."(buf + pos);")
            end
            emit("pos += "..ref..".len;")
        else
            local u = t:gsub("i","u")
            if t=="f32" then
                emit((encode and "put" or "get").."_f32(buf + pos, &"..ref..");")
            elseif encode then
                emit("put_"..u.."(buf + pos, "..ref..");")
            elseif u~=t then
                emit(ctype[u].." bits_"..k.." = get_"..u.."(buf + pos);")
                emit("memcpy(&"..ref..", &bits_"..k..", sizeof bits_"..k..");")
            else
                emit(ref.." = get_"..t.."(buf + pos);")
            end
            emit("pos += "..s.width[t]..";")
        end
    end
    local consumed = #r.fields>0 and "pos" or "N2T_DRAW_HEADER_SIZE"
    if not encode then
        checks("tmp.")
        if draw then emit("if ("..consumed.." != len) return -EINVAL;") end
        emit("*msg = tmp;")
    end
    emit("return (int)"..consumed..";")
    c("}\n")
end

return function(s)
    local banner="/* "..s.banner.." */"
    local header,source={banner},{banner,s.template("primitives.c"):sub(1,-2)}
    local function h(line) table.insert(header,line) end
    local function c(line) table.insert(source,line) end
    h([[#ifndef N2T_PROTO_H
#define N2T_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
]])
    for _,v in ipairs(s.constants) do
        local key,value=v[1],v[2]
        if key=="MAGIC_U32" then
            h('#define N2T_MAGIC "'..s.magic..'"')
            value=string.format("UINT32_C(0x%08x)",value)
        elseif not key:match("^VERSION") then value=value.."u" end
        h("#define N2T_"..key.." "..value)
    end
    h("")
    for _,e in ipairs(s.enums) do
        h("enum n2t_"..e.name.." {")
        for _,item in ipairs(e.entries) do
            h("    N2T_"..e.prefix.."_"..item.name.." = "..item.opcode..",")
        end
        h("};\n")
        if e.name=="cap" then
            h("#define N2T_FOR_EACH_CAP(X) \\")
            for i,item in ipairs(e.entries) do
                h("    X("..item.name..")"..(i<#e.entries and " \\" or "\n"))
            end
        end
    end
    local sig="const char *n2t_opcode_name(uint16_t opcode)"
    h(sig..";\n")
    h(s.template("slices.h"):sub(1,-2))
    c(sig.."\n{\n    switch (opcode) {")
    for _,m in ipairs(s.messages) do c('    case N2T_OP_'..m.name..': return "'..m.name..'";') end
    c('    default: return "UNKNOWN";\n    }\n}\n')
    for _,r in ipairs(s.records) do
        if r.target then h("/* Target: "..r.target.." */") end
        h("typedef struct n2t_"..r.name.." {")
        for _,f in ipairs(r.fields) do
            h("    "..ctype[f[2]].." "..f[1]..";"..(f[3] and " /* "..f[3].." */" or ""))
        end
        if #r.fields==0 then h("    uint8_t unused; /* no wire fields */") end
        h("} n2t_"..r.name..";")
        codec(s,r,true,h,c)
        codec(s,r,false,h,c)
        h("")
    end
    h("#ifdef __cplusplus\n}\n#endif\n#endif\n")
    return {["n2t_proto.h"]=table.concat(header,"\n"),["n2t_proto.c"]=table.concat(source,"\n")}
end
