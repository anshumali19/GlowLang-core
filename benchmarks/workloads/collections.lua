local l = {}
local i = 0
while i < 1000000 do
    l[#l + 1] = i * 2
    i = i + 1
end
local s = 0
for _, x in ipairs(l) do
    s = s + x
end
local d = {}
i = 0
while i < 200000 do
    d["k" .. i] = i
    i = i + 1
end
local hits = 0
i = 0
while i < 200000 do
    if d["k" .. i] == i then
        hits = hits + 1
    end
    i = i + 1
end
print(s)
print(hits)
