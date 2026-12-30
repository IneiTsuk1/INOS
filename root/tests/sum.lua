-- The Adler-32 sum of a file, as zlib has it: for tests that copy files (tests/disktest.py).
local f, err = io.open(arg[1], "rb")
if not f then print(err) os.exit(1) end
local a, b = 1, 0
while true do
    local data = f:read(4096)
    if not data then break end
    for i = 1, #data, 64 do
        local bytes = { data:byte(i, math.min(i + 63, #data)) }
        for k = 1, #bytes do a = a + bytes[k]; b = b + a end
    end
    a, b = a % 65521, b % 65521
end
print(string.format("sum %08x", b << 16 | a))
