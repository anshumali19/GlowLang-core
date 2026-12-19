parts = []
i = 0
while i < 200_000
  parts << "item" + i.to_s
  i += 1
end
total = 0
parts.each { |p| total += p.length }
csv = "a,b,c,d,e,f,g,h"
n = 0
i = 0
while i < 50_000
  n += csv.split(",").length
  i += 1
end
puts total
puts n
