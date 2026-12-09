-- Place every crafting machine with every fluid recipe it can make and record
-- which fluid box (prototype index) the game gives each fluid.
local function fluids(list)
  local n = 0
  for _, x in pairs(list or {}) do if x.type == "fluid" then n = n + 1 end end
  return n
end

local function probe()
  local s = game.surfaces[1]
  local out, x = {}, 0
  for name, p in pairs(prototypes.get_entity_filtered({ { filter = "type", type = "assembling-machine" } })) do
    local nboxes = #(p.fluidbox_prototypes or {})
    if nboxes >= 2 then
      for rname, r in pairs(prototypes.recipe) do
        local cats = {}
        local okc, c1 = pcall(function() return r.category end)
        if okc and c1 then cats[#cats + 1] = c1 end
        local okm, cs = pcall(function() return r.categories end)
        if okm and cs then for k, v in pairs(cs) do cats[#cats + 1] = type(k) == "string" and k or v end end
        local can = false
        for _, c in pairs(cats) do if p.crafting_categories[c] then can = true end end
        if can and (fluids(r.ingredients) + fluids(r.products)) > 0 then
          x = x + 20
          local area = { { x - 8, -8 }, { x + 8, 8 } }
          local tiles = {}
          for tx = x - 8, x + 8 do for ty = -8, 8 do tiles[#tiles + 1] = { name = "lab-dark-1", position = { tx, ty } } end end
          s.set_tiles(tiles)
          for _, e in pairs(s.find_entities(area)) do if e.valid and e.type ~= "character" then e.destroy() end end
          local ok, e = pcall(function() return s.create_entity({ name = name, position = { x, 0 }, force = "player" }) end)
          if ok and e then
            local set = pcall(function() e.set_recipe(rname) end)
            if set then
              local boxes = {}
              for i = 1, e.fluids_count do
                local f = e.get_fluid_filter(i)
                local conns = {}
                for _, c in pairs(e.get_fluid_box_pipe_connections(i) or {}) do
                  local pos = c.position
                  conns[#conns + 1] = { pos.x - x, pos.y, c.flow_direction }
                end
                boxes[#boxes + 1] = { slot = i, filter = f and f.name or "", conns = conns }
              end
              out[#out + 1] = { machine = name, recipe = rname, boxes = boxes }
            end
            e.destroy()
          end
        end
      end
    end
  end
  helpers.write_file("fbpg-fluidboxes.json", helpers.table_to_json(out), false)
end

script.on_event(defines.events.on_tick, function(ev)
  if ev.tick >= 1 then probe(); script.on_event(defines.events.on_tick, nil) end
end)
