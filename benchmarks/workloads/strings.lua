local parts = {}
local i = 0
while i < 200000 do
    parts[#parts + 1] = "item" .. i
    i = i + 1
end
local total = 0
for _, p in ipairs(parts) do
    total = total + #p
end
local csv = "a,b,c,d,e,f,g,h"
local n = 0
i = 0
while i < 50000 do
    local fields = {}
    for f in string.gmatch(csv, "[^,]+") do
        fields[#fields + 1] = f
    end
    n = n + #fields
    i = i + 1
end
print(total)
print(n)
