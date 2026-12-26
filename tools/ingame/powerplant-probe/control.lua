-- FBPG power plant probe. tools/ingame_powerplant_probe.py writes job.lua next
-- to this file. First tick: landfill (pumps refuse lab tiles), import the blueprint string and build it
-- as a player would, with water in front of its offshore pumps. A store without
-- limits on every electric network gives the power to start and takes what is
-- left over: its change is the plant's net output.
local job = require("job")

local status_name = {}
for k, v in pairs(defines.entity_status) do status_name[v] = k end
local step = { [0] = { 0, -1 }, [4] = { 1, 0 }, [8] = { 0, 1 }, [12] = { -1, 0 } }

local function setup()
  local surface, force = game.surfaces["nauvis"], game.forces["player"]
  force.enable_all_recipes()
  local half = job.half
  surface.request_to_generate_chunks({ 0, 0 }, math.ceil(half / 32) + 1)
  surface.force_generate_chunk_requests()
  local tiles = {}
  for x = -half, half - 1 do
    for y = -half, half - 1 do tiles[#tiles + 1] = { name = "landfill", position = { x, y } } end
  end
  surface.set_tiles(tiles, true, true, true)
  for _, e in pairs(surface.find_entities()) do
    if e.valid and e.type ~= "character" then e.destroy() end
  end
  surface.peaceful_mode = true
  game.map_settings.enemy_expansion.enabled = false

  local built, failed = 0, {}
  local inventory = game.create_inventory(1)
  storage.import = inventory[1].import_stack(job.blueprint)
  local function ghosts_of()
    return inventory[1].build_blueprint({ surface = surface, force = force, position = { 0, 0 }, build_mode = defines.build_mode.forced })
  end
  -- Pumps only get a ghost at a shore: a first try shows where the blueprint lands.
  local ghosts, left, top = ghosts_of(), math.huge, math.huge
  for _, g in pairs(ghosts) do
    left, top = math.min(left, g.position.x), math.min(top, g.position.y)
    g.destroy()
  end
  for _, p in pairs(job.pumps) do -- three tiles of water across, as a pump asks for
    local s, water = step[p.dir], {}
    for i = 1, 2 do
      for side = -1, 1 do
        water[#water + 1] = { name = "water", position = { left + p.x + s[1] * i + s[2] * side, top + p.y + s[2] * i + s[1] * side } }
      end
    end
    surface.set_tiles(water, true, false, false)
  end
  ghosts = ghosts_of()
  for _, g in pairs(ghosts) do
    if g.valid then
      local at = g.ghost_name .. " at " .. g.position.x .. "," .. g.position.y
      local plan = g.insert_plan
      local _, ent = g.revive({ raise_revive = true })
      if ent and ent.valid then
        built = built + 1
        for _, want in pairs(plan or {}) do
          for _, slot in pairs(want.items.in_inventory or {}) do
            local inv = ent.get_inventory(slot.inventory)
            if inv then inv.insert({ name = want.id.name, count = slot.count or 1 }) end
          end
        end
      else
        failed[#failed + 1] = at
      end
    end
  end
  storage.fuel_in, storage.fuel_out, storage.used = {}, {}, 0
  for _, panel in pairs(surface.find_entities_filtered({ name = "display-panel" })) do
    local text = panel.get_or_create_control_behavior() and panel.display_panel_text or ""
    for _, b in pairs(surface.find_entities_filtered({ position = panel.position, radius = 1.2, type = "transport-belt" })) do
      if text == "Uranium fuel cells" then table.insert(storage.fuel_in, b) end
      if text == "Used fuel cells" then table.insert(storage.fuel_out, b) end
    end
    if text == "Gas / Fuel" then -- an infinity pipe in place of the first pipe
      for _, e in pairs(surface.find_entities_filtered({ name = "pipe", position = { panel.position.x + 1, panel.position.y } })) do
        local pos = e.position
        e.destroy()
        surface.create_entity({ name = "infinity-pipe", position = pos, force = force })
            .set_infinity_pipe_filter({ name = "petroleum-gas", percentage = 1, mode = "at-least" })
      end
    end
  end
  storage.built, storage.failed, storage.ghosts = built, failed, #ghosts
end

local function connect_networks()
  local surface, force = game.surfaces["nauvis"], game.forces["player"]
  local n, seen = 0, {}
  storage.stores = {}
  for _, p in pairs(surface.find_entities_filtered({ type = "electric-pole" })) do
    local id = p.electric_network_id
    if id and not seen[id] then
      n = n + 1
      local pos = { -job.half + 6 + 8 * n, -job.half + 6 }
      local e = surface.create_entity({ name = "electric-energy-interface", position = pos, force = force })
      local w = surface.create_entity({ name = "medium-electric-pole", position = { pos[1] + 3, pos[2] }, force = force })
      e.power_production = 0
      if job.load then -- a consumer of its own instead of a store
        e.electric_buffer_size, e.power_usage = job.load * 1e6 / 30, job.load * 1e6 / 60
        e.energy = e.electric_buffer_size
      else
        e.electric_buffer_size, e.power_usage, e.energy = 1e15, 0, 9e9
      end
      local copper = defines.wire_connector_id.pole_copper
      w.get_wire_connector(copper, true).connect_to(p.get_wire_connector(copper, true), false)
      seen[id], seen[p.electric_network_id] = true, true
      storage.stores[#storage.stores + 1] = e
    end
  end
  storage.net_count = n
  -- Space Exploration's meteors would take the plant apart.
  for _, e in pairs(surface.find_entities()) do e.destructible = false end
  storage.gens = surface.find_entities_filtered({ type = "generator" })
  storage.reactors = surface.find_entities_filtered({ type = "reactor" })
  if job.warm then
    for _, e in pairs(surface.find_entities_filtered({ name = { "nuclear-reactor", "heat-pipe", "heat-exchanger" } })) do e.temperature = job.warm end
  end
  storage.burners = surface.find_entities_filtered({ type = "boiler" })
end

local function fuel()
  for _, e in pairs(storage.burners) do
    if e.burner then e.get_fuel_inventory().insert({ name = "coal", count = 5 }) end
  end
  for _, b in pairs(storage.fuel_in) do
    for l = 1, 2 do b.get_transport_line(l).insert_at_back({ name = "uranium-fuel-cell", count = 1 }) end
  end
  for _, b in pairs(storage.fuel_out) do
    for l = 1, 2 do
      local line = b.get_transport_line(l)
      storage.used = storage.used + line.get_item_count()
      line.clear()
    end
  end
  if #storage.fuel_in == 0 then
    for _, e in pairs(storage.reactors) do
      e.get_fuel_inventory().insert({ name = "uranium-fuel-cell", count = 5 })
      e.get_burnt_result_inventory().clear()
    end
  end
end

-- The game takes no more than 10 GJ at once: a large plant needs refills to start.
local function refill()
  for _, e in pairs(storage.stores) do
    if e.energy < 5e9 then
      storage.given = (storage.given or 0) - e.energy
      e.energy = 9e9
      storage.given = storage.given + e.energy
    end
  end
end

local function stored()
  local sum = 0
  for _, e in pairs(storage.stores) do sum = sum + e.energy end
  return sum - (storage.given or 0)
end

script.on_event(defines.events.on_tick, function()
  local t = game.tick
  if storage.done then return end
  if not storage.built then setup() return end
  if not storage.net_count then
    connect_networks()
    storage.net, storage.gross, storage.sum, storage.samples, storage.heat, storage.last = {}, {}, 0, 0, {}, stored()
  end
  if t % 15 == 0 then fuel() end
  if not job.load and t % 10 == 0 then refill() end
  if job.load then -- power to start for the first minutes
    for _, e in pairs(storage.stores) do e.power_production = t < 5 * 3600 and job.load * 1e6 / 60 or 0 end
  end
  if t % 60 == 30 then
    for _, e in pairs(storage.gens) do storage.sum = storage.sum + e.energy_generated_last_tick * 60 / 1e6 end
    storage.samples = storage.samples + 1
    for _, r in pairs(storage.reactors) do storage.hottest = math.max(storage.hottest or 0, r.temperature) end
  end
  if t % 3600 == 0 then -- MW over the last minute
    local now = stored()
    table.insert(storage.net, (now - storage.last) / 60 / 1e6)
    table.insert(storage.gross, storage.sum / storage.samples)
    storage.last, storage.sum, storage.samples = now, 0, 0
    if storage.reactors[1] then
      table.insert(storage.heat, { math.floor(storage.reactors[1].temperature), math.floor(storage.hottest), storage.used })
      storage.hottest = 0
    end
  end
  if t >= job.ticks then
    storage.done = true
    local surface, by, temps = game.surfaces["nauvis"], {}, {}
    for _, e in pairs(surface.find_entities_filtered({ type = { "reactor", "boiler", "generator", "offshore-pump", "assembling-machine", "furnace", "heat-pipe", "beacon", "inserter" } })) do
      local s = e.type == "heat-pipe" and "" or status_name[e.status] or "?"
      by[e.name] = by[e.name] or {}
      by[e.name][s] = (by[e.name][s] or 0) + 1
      if e.type == "heat-pipe" or e.type == "reactor" or e.name == "heat-exchanger" then
        temps[#temps + 1] = { e.name, e.position.x, e.position.y, math.floor(e.temperature) }
      end
      if e.type == "assembling-machine" and (s == "no_power" or s == "disabled_by_script" or s == "low_power") then
        temps[#temps + 1] = { e.name .. " " .. s, e.position.x, e.position.y, 0 }
      end
    end
    local uses, pole = {}, surface.find_entities_filtered({ type = "electric-pole", limit = 1 })[1]
    if pole then
      local stats = pole.electric_network_statistics
      for name in pairs(stats.input_counts) do
        uses[name] = stats.get_flow_count({ name = name, category = "input", precision_index = defines.flow_precision_index.one_minute }) * 60 / 1e6
      end
    end
    helpers.write_file("fbpg-powerplant.json", helpers.table_to_json({ import = storage.import, built = storage.built, ghosts = storage.ghosts,
      failed = storage.failed, networks = storage.net_count, net = storage.net, gross = storage.gross, heat = storage.heat,
      uses = uses, feeds = #storage.fuel_in, status = by, temperatures = temps }), false)
  end
end)
