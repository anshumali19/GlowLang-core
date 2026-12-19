l = []
i = 0
while i < 1_000_000
  l << i * 2
  i += 1
end
s = 0
l.each { |x| s += x }
d = {}
i = 0
while i < 200_000
  d["k" + i.to_s] = i
  i += 1
end
hits = 0
i = 0
while i < 200_000
  hits += 1 if d["k" + i.to_s] == i
  i += 1
end
puts s
puts hits
