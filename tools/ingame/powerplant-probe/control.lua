-- FBPG power plant probe. tools/ingame_powerplant_probe.py writes job.lua next
-- to this file. First tick: lab tiles, build the plant, put water in front of
-- its offshore pumps and load every electric network without limit. Then keep
-- reactors and boilers fuelled and record what the generators make.
local job = require("job")

local status_name = {}
for k, v in pairs(defines.entity_status) do status_name[v] = k end

local function setup()
  local surface, force = game.surfaces["nauvis"], game.forces["player"]
  force.enable_all_recipes()
  local half = job.half
  surface.request_to_generate_chunks({ 0, 0 }, math.ceil(half / 32) + 1)
  surface.force_generate_chunk_requests()
  local tiles = {}
  for x = -half, half - 1 do
    for y = -half, half - 1 do tiles[#tiles + 1] = { name = "lab-dark-1", position = { x, y } } end
  end
  surface.set_tiles(tiles, true, true, true)
  for _, e in pairs(surface.find_entities()) do
    if e.valid and e.type ~= "character" then e.destroy() end
  end
  surface.peaceful_mode = true
  game.map_settings.enemy_expansion.enabled = false

  local built, failed = 0, {}
  local step = { [0] = { 0, -1 }, [4] = { 1, 0 }, [8] = { 0, 1 }, [12] = { -1, 0 } }
  for _, e in ipairs(job.entities) do
    local pos = { e.x + job.dx, e.y + job.dy }
    if e.name == "offshore-pump" then -- water where the pump faces
      local s, water = step[e.dir], {}
      for i = 1, 2 do water[i] = { name = "water", position = { pos[1] + s[1] * i, pos[2] + s[2] * i } } end
      surface.set_tiles(water, true, false, false)
    end
    local free = e.name == "offshore-pump" or
        surface.can_place_entity({ name = e.name, position = pos, direction = e.dir, force = force })
    local ent = free and surface.create_entity({ name = e.name, position = pos, direction = e.dir, force = force, recipe = e.recipe })
    if ent then built = built + 1 else failed[#failed + 1] = e.name .. " at " .. e.x .. "," .. e.y end
  end
  if job.gas then -- in place of the first pipe, where the label asks for it
    for _, e in pairs(surface.find_entities_filtered({ name = "pipe", position = { job.gas[1] + job.dx, job.gas[2] + job.dy } })) do e.destroy() end
    local p = surface.create_entity({ name = "infinity-pipe", position = { job.gas[1] + job.dx, job.gas[2] + job.dy }, force = force })
    p.set_infinity_pipe_filter({ name = "petroleum-gas", percentage = 1, mode = "at-least" })
  end
  storage.built, storage.failed = built, failed
  storage.nets = {}
end

local function load_networks()
  local surface, force = game.surfaces["nauvis"], game.forces["player"]
  local n = 0
  for _, p in pairs(surface.find_entities_filtered({ type = "electric-pole" })) do
    local id = p.electric_network_id
    if id and not storage.nets[id] then
      n = n + 1
      local pos = { -job.half + 6 + 8 * n, -job.half + 6 }
      local e = surface.create_entity({ name = "electric-energy-interface", position = pos, force = force })
      local w = surface.create_entity({ name = "medium-electric-pole", position = { pos[1] + 3, pos[2] }, force = force })
      e.electric_buffer_size = 1e13
      e.energy = 1e9 -- starts the electric pumps
      e.power_production, e.power_usage = 0, 0
      local copper = defines.wire_connector_id.pole_copper
      w.get_wire_connector(copper, true).connect_to(p.get_wire_connector(copper, true), false)
      storage.nets[p.electric_network_id] = p
      storage.nets[id] = p
    end
  end
  storage.net_count = n
  -- Space Exploration's meteors would take the plant apart.
  for _, e in pairs(surface.find_entities()) do e.destructible = false end
end

local function fuel()
  local surface = game.surfaces["nauvis"]
  for _, e in pairs(surface.find_entities_filtered({ type = { "reactor", "boiler" } })) do
    local inv = e.get_fuel_inventory()
    if inv and e.burner then
      inv.insert({ name = e.type == "reactor" and "uranium-fuel-cell" or "coal", count = 5 })
      local burnt = e.get_burnt_result_inventory()
      if burnt then burnt.clear() end
    end
  end
end

-- MW right now: generators report it themselves, solar panels only through the network.
local function sample()
  local sum = 0
  for _, e in pairs(game.surfaces["nauvis"].find_entities_filtered({ type = "generator" })) do sum = sum + e.energy_generated_last_tick end
  storage.sum, storage.samples = (storage.sum or 0) + sum * 60 / 1e6, (storage.samples or 0) + 1
end

local function solar_joules()
  local sum, seen = 0, {}
  for _, p in pairs(game.surfaces["nauvis"].find_entities_filtered({ type = "electric-pole" })) do
    if p.electric_network_id and not seen[p.electric_network_id] then
      seen[p.electric_network_id] = true
      sum = sum + (p.electric_network_statistics.output_counts["solar-panel"] or 0)
    end
  end
  return sum
end

script.on_event(defines.events.on_tick, function()
  local t = game.tick
  if storage.done then return end
  if not storage.built then setup() return end
  if not storage.net_count then load_networks() end
  if t % 60 == 0 then fuel() end
  storage.series = storage.series or {}
  if t % 60 == 30 then sample() end
  if t % 3600 == 0 then -- MW over the last minute
    local solar = solar_joules()
    storage.series[#storage.series + 1] = storage.sum / storage.samples + (solar - (storage.solar or 0)) / 60 / 1e6
    storage.sum, storage.samples, storage.solar = 0, 0, solar
  end
  if t >= job.ticks then
    storage.done = true
    local surface, by, temps = game.surfaces["nauvis"], {}, {}
    for _, e in pairs(surface.find_entities_filtered({ type = { "reactor", "boiler", "generator", "offshore-pump", "assembling-machine", "furnace", "heat-pipe" } })) do
      local s = e.type == "heat-pipe" and "" or status_name[e.status] or "?"
      by[e.name] = by[e.name] or {}
      by[e.name][s] = (by[e.name][s] or 0) + 1
      if e.type ~= "generator" and e.temperature then
        temps[#temps + 1] = { e.name, e.position.x - job.dx, e.position.y - job.dy, math.floor(e.temperature) }
      end
    end
    helpers.write_file("fbpg-powerplant.json", helpers.table_to_json({ built = storage.built, failed = storage.failed,
      networks = storage.net_count, mw_by_minute = storage.series, status = by, temperatures = temps }), false)
  end
end)
