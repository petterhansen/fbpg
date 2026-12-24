-- FBPG in-game test. tools/ingame_test.py writes job.lua next to this file,
-- creates a map (on_init stores nothing) and runs it with --benchmark.
-- First tick: lab tiles, build the blueprint, power it, hook up sources and sinks.
-- Then: feed and drain every tick, sample machine status, write the result.
local job = require("job")

local RESULT = "fbpg-result.json"
local SAMPLE = 30 -- ticks between status samples

local status_name = {}
for k, v in pairs(defines.entity_status) do status_name[v] = k end

local function pos_of(e) return { x = e.position.x, y = e.position.y } end

-- world position -> layout position (as in the blueprint)
local function to_layout(p) return { x = p.x - storage.off.x, y = p.y - storage.off.y } end

local function write_result(r)
  helpers.write_file(RESULT, helpers.table_to_json(r), false)
end

local function fail(msg)
  storage.done = true
  write_result({ target = job.target, error = msg, tick = game.tick })
end

local function product_amount(p)
  local a = p.amount or ((p.amount_min or 0) + (p.amount_max or 0)) / 2
  return a * (p.independent_probability or p.probability or 1) + (p.extra_count_fraction or 0)
end

-- Lab tiles over the area, nothing else on it.
local function prepare_surface(surface, half)
  local r = math.ceil(half / 32) + 1
  surface.request_to_generate_chunks({ 0, 0 }, r)
  surface.force_generate_chunk_requests()
  local tiles = {}
  for x = -half, half - 1 do
    for y = -half, half - 1 do
      tiles[#tiles + 1] = { name = ((x + y) % 2 == 0) and "lab-dark-1" or "lab-dark-2", position = { x, y } }
    end
  end
  surface.set_tiles(tiles, true, true, true)
  for _, e in pairs(surface.find_entities_filtered({ area = { { -half, -half }, { half, half } } })) do
    if e.valid and e.type ~= "character" then e.destroy() end
  end
  surface.peaceful_mode = true
  game.map_settings.pollution.enabled = false
  game.map_settings.enemy_expansion.enabled = false
  game.map_settings.enemy_evolution.enabled = false
end

-- Offset from blueprint to world: the one that puts most anchors on a ghost.
local function find_offset(ghosts)
  local at = {}
  for _, g in pairs(ghosts) do
    if g.valid then at[g.ghost_name .. "|" .. g.position.x .. "|" .. g.position.y] = true end
  end
  local a1 = job.anchors[1]
  local best, best_n = nil, -1
  for _, g in pairs(ghosts) do
    if g.valid and g.ghost_name == a1.name then
      local dx, dy = g.position.x - a1.x, g.position.y - a1.y
      local n = 0
      for _, a in ipairs(job.anchors) do
        if at[a.name .. "|" .. (a.x + dx) .. "|" .. (a.y + dy)] then n = n + 1 end
      end
      if n > best_n then best, best_n = { x = dx, y = dy }, n end
    end
  end
  return best, best_n
end

-- One electric-energy-interface per electric network, inside a pole's supply area.
local function power(surface, force, area)
  local poles = surface.find_entities_filtered({ area = area, type = "electric-pole" })
  local nets, placed = {}, {}
  for _, p in pairs(poles) do
    local id = p.electric_network_id
    if id and not nets[id] then
      local d = p.prototype.get_supply_area_distance() - 1
      local done = false
      for r = 1, math.floor(d) do
        for dx = -r, r do
          for dy = -r, r do
            if not done and (math.abs(dx) == r or math.abs(dy) == r) then
              local pos = { math.floor(p.position.x) + dx, math.floor(p.position.y) + dy }
              if surface.can_place_entity({ name = "electric-energy-interface", position = pos, force = force }) then
                local e = surface.create_entity({ name = "electric-energy-interface", position = pos, force = force })
                if e then
                  e.electric_buffer_size = 1e12
                  e.power_production = 1e11
                  e.power_usage = 0
                  placed[#placed + 1] = to_layout(e.position)
                  done = true
                end
              end
            end
          end
        end
      end
      -- No free tile within reach: feed it by wire from beside the layout.
      if not done then
        local pos = { area[1][1] + 4, area[1][2] + 4 + 8 * #placed }
        local e = surface.create_entity({ name = "electric-energy-interface", position = pos, force = force })
        local w = surface.create_entity({ name = "medium-electric-pole", position = { pos[1] + 3, pos[2] }, force = force })
        if e and w then
          e.electric_buffer_size = 1e12
          e.power_production = 1e11
          e.power_usage = 0
          local copper = defines.wire_connector_id.pole_copper
          done = w.get_wire_connector(copper, true).connect_to(p.get_wire_connector(copper, true), false)
          if done then placed[#placed + 1] = to_layout(e.position) end
        end
      end
      nets[id] = done
    end
  end
  local n, unpowered = 0, 0
  for _, ok in pairs(nets) do
    n = n + 1
    if not ok then unpowered = unpowered + 1 end
  end
  return { poles = #poles, networks = n, unpowered_networks = unpowered, interfaces = placed }
end

local function fluid_temp(name)
  local t = storage.min_temp[name]
  if t then return t end
  return prototypes.fluid[name] and prototypes.fluid[name].default_temperature or 15
end

local function setup()
  local surface = game.surfaces["nauvis"]
  local force = game.forces["player"]
  force.enable_all_recipes()
  force.inserter_stack_size_bonus = job.inserter_bonus or 0 -- no research by default
  if job.inserter_research then -- Factorio 2.0's inserter capacity bonus 1..N, as the layout assumes
    local normal, bulk = { 0, 0, 1, 1, 1, 1, 1, 2 }, { 0, 1, 2, 3, 4, 6, 8, 10 }
    force.inserter_stack_size_bonus = normal[job.inserter_research + 1]
    force.bulk_inserter_capacity_bonus = bulk[job.inserter_research + 1]
  end
  local half = math.ceil(math.max(job.bbox[3] - job.bbox[1], job.bbox[4] - job.bbox[2]) / 2) + 24
  prepare_surface(surface, half)

  local inv = game.create_inventory(1)
  local stack = inv[1]
  -- 1 = imported with errors (e.g. unknown entity names); those are listed below as missing.
  local imp = stack.import_stack(job.bp)
  if imp == -1 then
    -- Find out why: set the entities one by one, report the first that fails.
    local ok, why = pcall(function()
      local bp = helpers.json_to_table(helpers.decode_string(job.bp:sub(2)))
      stack.set_stack({ name = "blueprint" })
      for _, be in ipairs(bp.blueprint.entities) do
        local ok2, err = pcall(stack.set_blueprint_entities, { be })
        if not ok2 then return helpers.table_to_json(be) .. ": " .. tostring(err) end
      end
      return "every entity alone imports"
    end)
    return fail("import_stack failed: " .. tostring(why))
  end
  storage.import_errors = imp == 1
  local known = {}
  for _, be in pairs(stack.get_blueprint_entities() or {}) do known[be.name] = true end
  local unknown = {}
  for n in pairs(job.names) do if not known[n] then unknown[#unknown + 1] = n end end
  storage.unknown = unknown
  -- A stack is centred on the cleared area.
  local first_y = -math.floor(((job.copies or 1) - 1) * (job.tile_h or 0) / 2)
  local ghosts = stack.build_blueprint({ surface = surface, force = force, position = { 0, first_y },
    build_mode = defines.build_mode.forced, skip_fog_of_war = false })
  if not ghosts or #ghosts == 0 then return fail("build_blueprint placed nothing") end
  local off, hits = find_offset(ghosts)
  if not off then return fail("could not locate the blueprint after building it") end
  -- Further copies of a tileable blueprint, stamped one below the other as a player would.
  for i = 1, (job.copies or 1) - 1 do
    stack.import_stack(job.bp)
    for _, g in pairs(stack.build_blueprint({ surface = surface, force = force, position = { 0, first_y + i * job.tile_h },
      build_mode = defines.build_mode.forced, skip_fog_of_war = false })) do ghosts[#ghosts + 1] = g end
  end
  inv.destroy()
  storage.off = off

  local r = { target = job.target, planned = job.planned, entities = #ghosts, anchors_matched = hits,
    import_errors = storage.import_errors, unknown_entities = storage.unknown,
    anchors = #job.anchors, build_failed = {} }
  for _, g in pairs(ghosts) do
    if g.valid then
      local name, p = g.ghost_name, pos_of(g)
      local _, ent = g.revive({ raise_revive = false })
      if not ent then r.build_failed[#r.build_failed + 1] = { name = name, pos = to_layout(p) } end
    end
  end
  storage.missing_ghosts = #job.anchors - hits

  local area = { { -half, -half }, { half, half } }
  storage.area = area
  -- SE meteor showers hit Nauvis: make everything indestructible and showers rare.
  pcall(function() settings.global["se-meteor-interval"] = { value = 2880 } end)
  for _, e in pairs(surface.find_entities_filtered({ area = area, force = force })) do e.destructible = false end
  storage.deaths = {}
  r.power = power(surface, force, area)

  -- Machines, their recipes, what they make and use.
  storage.machines = {}
  storage.min_temp = {}
  local produced, consumed = {}, {}
  for _, m in pairs(surface.find_entities_filtered({ area = area, type = { "assembling-machine", "furnace" } })) do
    local rec = m.get_recipe()
    local bb = m.bounding_box
    local info = { e = m, name = m.name, pos = to_layout(m.position), recipe = rec and rec.name or nil,
      box = { to_layout(bb.left_top), to_layout(bb.right_bottom) },
      counts = {}, samples = 0 }
    if rec then
      info.energy = rec.energy
      info.target_per_craft = 0
      for _, p in pairs(rec.products) do
        if p.type == "item" then produced[p.name] = true end
        if p.name == job.target then info.target_per_craft = info.target_per_craft + product_amount(p) end
      end
      for _, ing in pairs(rec.ingredients) do
        if ing.type == "item" then consumed[ing.name] = true end
        -- A recipe that needs its own main product cannot start by itself: hand it
        -- one craft's worth, as the player has to. Other returned items come in on belts.
        local fed = false
        for _, s in ipairs(job.sources) do fed = fed or s.name == ing.name end
        if ing.type == "item" and not fed then
          for _, p in pairs(rec.products) do
            if p.name == ing.name and product_amount(p) > ing.amount then
              r.seeded = r.seeded or {}
              r.seeded[ing.name] = (r.seeded[ing.name] or 0) + m.insert({ name = ing.name, count = ing.amount })
            end
          end
        end
        if ing.type == "fluid" and ing.minimum_temperature then
          storage.min_temp[ing.name] = math.max(storage.min_temp[ing.name] or -1e9, ing.minimum_temperature)
        end
      end
    end
    storage.machines[#storage.machines + 1] = info
  end
  r.machines = #storage.machines

  -- Inserters: status while measuring, and which machine they feed or empty.
  storage.inserters = {}
  for _, i in pairs(surface.find_entities_filtered({ area = area, type = "inserter" })) do
    storage.inserters[#storage.inserters + 1] = { e = i, name = i.name, pos = to_layout(i.position),
      pickup = to_layout(i.pickup_position), drop = to_layout(i.drop_position), counts = {}, samples = 0 }
  end

  storage.pumps = {}
  for _, p in pairs(surface.find_entities_filtered({ area = area, type = "pump" })) do
    storage.pumps[#storage.pumps + 1] = { e = p, pos = to_layout(p.position), counts = {}, samples = 0 }
  end

  -- Sources: script-fed belts, infinity pipes in place of the first pipe.
  storage.feeds, storage.fluid_feeds = {}, {}
  r.sources = {}
  for _, s in ipairs(job.sources) do
    local p = { s.x + 0.5 + off.x, s.y + 0.5 + off.y }
    local src = { item = s.name, type = s.type, pos = { x = s.x, y = s.y } }
    if s.type == "item" then
      local b = surface.find_entities_filtered({ position = p, type = { "transport-belt", "underground-belt", "splitter" } })[1]
      if b then
        storage.feeds[#storage.feeds + 1] = { e = b, name = s.name }
        src.how = "belt feed (" .. b.name .. ")"
      else
        src.how = "MISSING: no belt at the source tile"
      end
    else
      local e = surface.find_entities_filtered({ position = p, type = { "pipe", "pipe-to-ground", "pump", "storage-tank" } })[1]
      if e and e.fluids_count > 0 then
        if e.type == "pipe" then
          local pos = e.position
          e.destroy()
          local ip = surface.create_entity({ name = "infinity-pipe", position = pos, force = force })
          ip.set_infinity_pipe_filter({ name = s.name, percentage = 1, mode = "at-least", temperature = fluid_temp(s.name) })
          src.how = "infinity-pipe"
        else
          storage.fluid_feeds[#storage.fluid_feeds + 1] = { e = e, name = s.name, temp = fluid_temp(s.name) }
          src.how = "fluid insert into " .. e.name
        end
      else
        src.how = "MISSING: no fluid entity at the source tile"
      end
    end
    r.sources[#r.sources + 1] = src
  end

  -- Fluid drains: an infinity pipe that keeps nothing replaces the pipe; other
  -- fluid entities are emptied every tick.
  storage.fluid_drains = {}
  r.drains = {}
  for _, s in ipairs(job.drains or {}) do
    local p = { s.x + 0.5 + off.x, s.y + 0.5 + off.y }
    local d = { fluid = s.name, pos = { x = s.x, y = s.y } }
    local e = surface.find_entities_filtered({ position = p, type = { "pipe", "pipe-to-ground", "pump", "storage-tank" } })[1]
    if e and e.type == "pipe" then
      local pos = e.position
      e.destroy()
      local ip = surface.create_entity({ name = "infinity-pipe", position = pos, force = force })
      ip.set_infinity_pipe_filter({ name = s.name, percentage = 0, mode = "exactly" })
      d.how = "infinity-pipe"
    elseif e then
      storage.fluid_drains[#storage.fluid_drains + 1] = e
      d.how = "emptied " .. e.name
    else
      d.how = "MISSING: no fluid entity at the drain tile"
    end
    r.drains[#r.drains + 1] = d
  end

  -- Sinks: belt ends that lead nowhere drain the target and by-products.
  local sink_items = { [job.target] = true }
  for n in pairs(produced) do if not consumed[n] then sink_items[n] = true end end
  storage.sink_items = sink_items
  storage.sinks = {}
  for _, b in pairs(surface.find_entities_filtered({ area = area, type = { "transport-belt", "underground-belt" } })) do
    local n = b.belt_neighbours
    if #n.outputs == 0 and (b.type == "transport-belt" or b.belt_to_ground_type == "output") then
      local s = { e = b, pos = to_layout(b.position), got = {} }
      for _, t in ipairs(job.byproduct_ends or {}) do
        if math.floor(s.pos.x) == t.x and math.floor(s.pos.y) == t.y then s.all = true end
      end
      storage.sinks[#storage.sinks + 1] = s
    end
  end
  r.sinks = #storage.sinks
  -- Again, now with the energy interfaces and infinity pipes.
  for _, e in pairs(surface.find_entities_filtered({ area = area, force = force })) do e.destructible = false end
  storage.report = r
  storage.t0 = game.tick
end

local function feed()
  for _, f in pairs(storage.feeds) do
    if f.e.valid then
      for i = 1, f.e.get_max_transport_line_index() do
        local line = f.e.get_transport_line(i)
        local guard = 0
        while guard < 8 and line.can_insert_at_back() do
          line.insert_at_back({ name = f.name, count = 1 })
          guard = guard + 1
        end
      end
    end
  end
  for _, f in pairs(storage.fluid_feeds) do
    if f.e.valid then f.e.insert_fluid({ name = f.name, amount = 1000, temperature = f.temp }) end
  end
  for _, e in pairs(storage.fluid_drains or {}) do
    if e.valid then e.clear_fluid_inside() end
  end
end

local function fluid_made(name)
  local n = 0
  for _, s in pairs(game.surfaces) do
    n = n + game.forces.player.get_fluid_production_statistics(s).get_input_count(name)
  end
  return n
end

local function drain(counting)
  for _, s in pairs(storage.sinks) do
    if s.e.valid then
      for i = 1, s.e.get_max_transport_line_index() do
        local line = s.e.get_transport_line(i)
        for _, c in pairs(line.get_contents()) do
          if s.all or storage.sink_items[c.name] then
            local n = line.remove_item({ name = c.name, count = c.count })
            if counting then s.got[c.name] = (s.got[c.name] or 0) + n end
          end
        end
      end
    end
  end
end

local function sample()
  for _, list in pairs({ storage.machines, storage.pumps, storage.inserters or {} }) do
    for _, m in pairs(list) do
      if m.e.valid then
        local st = status_name[m.e.status] or tostring(m.e.status)
        m.counts[st] = (m.counts[st] or 0) + 1
        m.samples = m.samples + 1
      end
    end
  end
end

-- Fluid segments: fluid, amount, where.
local function fluid_segments()
  local segs = {}
  local surface = game.surfaces["nauvis"]
  for _, e in pairs(surface.find_entities_filtered({ area = storage.area,
    type = { "pipe", "pipe-to-ground", "pump", "infinity-pipe", "assembling-machine", "furnace" } })) do
    for i = 1, e.fluids_count do
      local id = e.has_fluid_segment(i) and e.get_fluid_segment_id(i) or nil
      if id then
        local s = segs[id]
        if not s then
          s = { id = id, entities = 0, machines = 0, at = to_layout(e.position), capacity = e.get_fluid_segment_capacity(i) }
          local f = e.get_fluid_segment_fluid(i)
          if f then s.fluid, s.amount = f.name, f.amount end
          local bb = e.get_fluid_segment_extent_bounding_box(i)
          if bb then
            local lt, rb = bb.left_top or bb[1], bb.right_bottom or bb[2]
            s.extent = math.max((rb.x or rb[1]) - (lt.x or lt[1]), (rb.y or rb[2]) - (lt.y or lt[2]))
          end
          segs[id] = s
        end
        s.entities = s.entities + 1
        if e.type == "assembling-machine" or e.type == "furnace" then s.machines = s.machines + 1 end
      end
    end
  end
  local out = {}
  for _, s in pairs(segs) do out[#out + 1] = s end
  return out
end

local function finish()
  local r = storage.report
  local secs = job.measure / 60
  local delivered = 0
  r.sink_totals = {}
  for _, s in pairs(storage.sinks) do
    for n, c in pairs(s.got) do
      r.sink_totals[n] = (r.sink_totals[n] or 0) + c
      if n == job.target then delivered = delivered + c end
    end
  end
  r.measure_seconds = secs
  r.delivered_per_s = delivered / secs
  local made = 0
  r.machine_report = {}
  for _, m in pairs(storage.machines) do
    local e = m.e
    local entry = { name = m.name, pos = m.pos, recipe = m.recipe, status = m.counts, samples = m.samples, box = m.box }
    if e.valid and m.energy then
      local crafts = e.products_finished - (m.start_finished or 0)
      entry.crafts = crafts
      local max = secs * e.crafting_speed / m.energy
      entry.utilization = max > 0 and crafts / max or 0
      made = made + crafts * (m.target_per_craft or 0)
      -- Ingredients short at the end (why a machine is starved).
      local rec = e.get_recipe()
      if rec and not e.is_crafting() then
        local inv = e.get_inventory(defines.inventory.crafter_input)
        local fl = e.get_fluid_contents()
        local short = {}
        for _, ing in pairs(rec.ingredients) do
          local have = ing.type == "fluid" and (fl[ing.name] or 0) or (inv and inv.get_item_count(ing.name) or 0)
          if have < ing.amount then short[#short + 1] = ing.name end
        end
        if #short > 0 then entry.short = short end
        if (m.counts.fluid_ingredient_shortage or 0) > 0 then
          -- Each fluid box: its filter, contents and which of its pipe connections lead anywhere.
          local ok, boxes = pcall(function()
            local out = {}
            for i = 1, e.fluids_count do
              local f, flt = e.get_fluid(i), e.get_fluid_filter(i)
              local b = { filter = flt and flt.name or nil, fluid = f and f.name or nil, amount = f and f.amount or 0, conns = {} }
              for _, c in pairs(e.get_fluid_box_pipe_connections(i) or {}) do
                local t = c.target
                b.conns[#b.conns + 1] = { at = to_layout(c.target_position or c.position),
                  type = c.flow_direction, to = t and t.name or nil }
              end
              out[#out + 1] = b
            end
            return out
          end)
          entry.boxes = ok and boxes or tostring(boxes)
        end
      end
    end
    r.machine_report[#r.machine_report + 1] = entry
  end
  -- Boilers have no recipe: read their steam from the production statistics.
  if made == 0 and prototypes.fluid[job.target] then
    made = fluid_made(job.target) - (storage.fluid_made_start or 0)
  end
  r.made_per_s = made / secs
  -- Belt contents at the end, per tile and lane (for diagnosing jams).
  r.belt_report = {}
  for _, b in pairs(game.surfaces[1].find_entities_filtered({ type = { "transport-belt", "underground-belt", "splitter" } })) do
    local lanes = {}
    for li = 1, b.get_max_transport_line_index() do
      local c = {}
      for _, it in pairs(b.get_transport_line(li).get_contents()) do c[it.name] = it.count end
      if next(c) then lanes[tostring(li)] = c end
    end
    if next(lanes) then r.belt_report[#r.belt_report + 1] = { pos = to_layout(b.position), name = b.name, lanes = lanes } end
  end
  r.inserter_report = {}
  for _, i in pairs(storage.inserters or {}) do
    r.inserter_report[#r.inserter_report + 1] = { name = i.name, pos = i.pos, pickup = i.pickup, drop = i.drop,
      status = i.counts, samples = i.samples }
  end
  r.pump_report = {}
  for _, p in pairs(storage.pumps) do
    r.pump_report[#r.pump_report + 1] = { pos = p.pos, status = p.counts, samples = p.samples }
  end
  local ok, segs = pcall(fluid_segments)
  r.fluid_segments = ok and segs or { error = tostring(segs) }
  r.deaths = storage.deaths
  r.tick = game.tick
  write_result(r)
  storage.done = true
end

script.on_event(defines.events.on_entity_died, function(ev)
  if not storage.deaths or #storage.deaths >= 50 then return end
  local e = ev.entity
  if e.force.name ~= "player" then return end
  storage.deaths[#storage.deaths + 1] = { name = e.name, pos = to_layout(e.position), tick = ev.tick,
    cause = ev.cause and ev.cause.valid and ev.cause.name or nil, damage = ev.damage_type and ev.damage_type.name or nil }
end)

script.on_event(defines.events.on_tick, function()
  if storage.done then return end
  if not storage.t0 then
    local ok, err = xpcall(setup, debug.traceback)
    if not ok then fail("setup error: " .. tostring(err)) end
    return
  end
  local t = game.tick - storage.t0
  feed()
  local measuring = t > job.warmup
  drain(measuring)
  if t == job.warmup then
    if prototypes.fluid[job.target] then storage.fluid_made_start = fluid_made(job.target) end
    for _, m in pairs(storage.machines) do
      if m.e.valid then m.start_finished = m.e.products_finished end
    end
  end
  if measuring and t % SAMPLE == 0 then sample() end
  if t >= job.warmup + job.measure then finish() end
end)
