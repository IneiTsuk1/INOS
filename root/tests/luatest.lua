-- Lua on inos (item 70): a real program as a test of the C library. Each
-- check names what it needs underneath: printf and strtod for numbers,
-- setjmp/longjmp for errors, FILEs for io, popen and system for os.
local failures, checks = 0, 0
local function check(ok, what)
  checks = checks + 1
  if not ok then
    failures = failures + 1
    print("  FAILED: " .. what)
  end
end

-- Numbers: tostring and string.format are printf; tonumber is strtod.
check(tostring(0.1) == "0.1", "tostring(0.1)")
check(tostring(1/3) == "0.33333333333333", "%.14g of 1/3")
check(string.format("%5.2f|%e|%g", 3.14159, 12345.678, 1e20) == " 3.14|1.234568e+04|1e+20", "string.format")
check(string.format("%a", 1.0) == "0x1p+0", "%a")
check(string.format("%q", 0.5) == "0x1p-1", "%q of a float")
check(tonumber("0x10") == 16 and tonumber("1e5") == 100000.0 and tonumber("  -2.5  ") == -2.5, "tonumber")
check(tonumber("0x1.8p1") == 3.0, "tonumber of a hex float")
check(math.type(10 // 3) == "integer" and 10 // 3 == 3 and 7 / 2 == 3.5 and -7 % 3 == 2, "integer and float arithmetic")
check(math.huge == 1/0 and -math.huge < 0 and (0/0) ~= (0/0), "inf and nan")
check(math.maxinteger + 1 == math.mininteger, "integers wrap")
check(2^53 == 9007199254740992.0 and 2^0.5 == math.sqrt(2), "pow")

-- The maths library.
local function near(a, b) return math.abs(a - b) <= 1e-12 * math.max(1, math.abs(b)) end
check(near(math.sin(math.pi / 6), 0.5) and near(math.cos(0), 1) and near(math.tan(math.pi / 4), 1), "sin cos tan")
check(near(math.exp(1), 2.718281828459045) and near(math.log(100, 10), 2) and math.log(8, 2) == 3, "exp and log")
check(math.floor(-2.5) == -3 and math.ceil(-2.5) == -2 and math.fmod(7, 3) == 1 and math.fmod(-7.5, 2) == -1.5, "floor ceil fmod")
check(near(math.atan(1, 1), math.pi / 4) and near(math.asin(1), math.pi / 2), "atan asin")
math.randomseed(42)
local r = math.random(1, 6)
check(r >= 1 and r <= 6, "random")

-- Strings and patterns.
check(("hello world"):gsub("o", "0") == "hell0 w0rld", "gsub")
check(("key = value"):match("^(%w+)%s*=%s*(%w+)$") == "key", "match with captures")
local words = {}
for w in ("the quick  brown fox"):gmatch("%a+") do words[#words + 1] = w end
check(#words == 4 and words[3] == "brown", "gmatch")
check(("%d items"):format(3) == "3 items" and ("abc"):rep(3, "-") == "abc-abc-abc", "format and rep")
check(("Hello"):upper() == "HELLO" and ("Hello"):byte(1) == 72 and string.char(72, 105) == "Hi", "upper byte char")
check(utf8.len("héllo") == 5 and utf8.char(233) == "é", "utf8")
check(string.pack("<i4", 1) == "\1\0\0\0" and string.unpack("<d", string.pack("<d", 1.5)) == 1.5, "pack and unpack")

-- Tables, closures, metatables, coroutines.
local t = {}
for i = 1, 1000 do t[i] = (i * 7919) % 1000 end
table.sort(t)
local sorted = true
for i = 2, #t do if t[i - 1] > t[i] then sorted = false end end
check(sorted and #t == 1000, "table.sort of 1000")
check(table.concat({1, 2, 3}, ",") == "1,2,3", "table.concat")
local function counter() local n = 0; return function() n = n + 1; return n end end
local c = counter(); c(); c()
check(c() == 3, "closures")
local v = setmetatable({}, { __add = function(a, b) return 42 end, __index = function(_, k) return k .. "!" end })
check(v + v == 42 and v.x == "x!", "metatables")
local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1); return b * 2 end)
check(co(1) == 2 and co(10) == 20, "coroutines")

-- Errors unwind with longjmp.
local ok, err = pcall(function() error({ code = 7 }) end)
check(not ok and err.code == 7, "pcall and error")
ok, err = pcall(function() local x = nil; return x.field end)
check(not ok and err:find("attempt to index") ~= nil, "a runtime error is caught")
local function down(n) if n == 0 then error("bottom") end; return down(n - 1) + 1 end
ok, err = pcall(down, 500)
check(not ok and err:find("bottom") ~= nil, "an error 500 calls down unwinds them all")
ok, err = pcall(string.rep, "x", -1, {})
check(not ok and err:find("bad argument") ~= nil, "an error from C code")
check(select("#", pcall(error)) == 2, "error with no value")
local f = load("return 1 + 1")
check(f and f() == 2, "load")
check(load("syntax error here") == nil, "load of bad code")

-- Files: io is stdio's FILEs.
local name = os.tmpname()
local file = assert(io.open(name, "w"))
for i = 1, 100 do file:write("line ", i, " ", i / 4, "\n") end
file:close()
local count, sum = 0, 0
for line in io.lines(name) do
  count = count + 1
  sum = sum + tonumber(line:match("([%d.]+)$"))
end
check(count == 100 and sum == 1262.5, "write then read lines")
file = assert(io.open(name, "r"))
check(file:read("n") == nil and file:read("l") == "line 1 0.25", "read a number, then a line")
file:seek("set", 5)
check(file:read(1) == "1" and file:seek() == 6, "seek")
check(#file:read("a") > 1000 and file:read("a") == "", "read all")
file:close()
check(os.rename(name, name .. ".2") and os.remove(name .. ".2") and io.open(name) == nil, "rename and remove")

-- Programs: io.popen and os.execute go through /bin/sh.
local p = assert(io.popen("seq 3 | wc -l"))
check(p:read("a"):match("%d+") == "3", "io.popen")
p:close()
local okay, how, code = os.execute("exit 3")
check(okay == nil and how == "exit" and code == 3, "os.execute gives the exit code")
p = assert(io.popen("GREETING=hello lua -e 'io.write(os.getenv(\"GREETING\"))'"))
check(p:read("a") == "hello" and os.getenv("NO_SUCH_VARIABLE") == nil, "os.getenv, through sh and another lua")
p:close()

-- Time.
local now = os.time()
check(now > 1700000000, "os.time")
check(os.date("!%Y-%m-%d %H:%M:%S", 0) == "1970-01-01 00:00:00", "os.date")
check(os.time({ year = 2000, month = 3, day = 1, hour = 0 }) == 951868800, "os.time of a date")
local start = os.clock()
local x = 0
for i = 1, 200000 do x = x + i end
check(os.clock() >= start, "os.clock")

-- A module in C, from a shared library.
local sys = require "sys"
local before = sys.now()
sys.sleep(0.02)
check(sys.now() - before >= 0.02 and sys.pid() > 0 and (sys.uname()) == "inos", "require loads a module written in C")
check(not pcall(sys.sleep, -1) and not pcall(require, "no-such-module"), "and its errors are Lua's")

collectgarbage()
check(collectgarbage("count") > 0, "the garbage collector")

print(string.format("luatest: %d checks, %d failed", checks, failures))
os.exit(failures == 0)
