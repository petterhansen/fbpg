-- Which resources Nauvis generates, and what each resource mines into.
-- Runs on a tick, not in on_init: Space Exploration builds its universe first.
local function probe()
  local out = { resources = {}, nauvis_autoplace = {} }
  for name, p in pairs(prototypes.entity) do
    if p.type == "resource" then
      local prods = {}
      for _, m in pairs((p.mineable_properties or {}).products or {}) do prods[#prods + 1] = m.type .. "-" .. m.name end
      out.resources[#out.resources + 1] = { name = name, category = p.resource_category, products = prods }
    end
  end
  local mg = game.surfaces.nauvis.map_gen_settings
  if mg.autoplace_settings and mg.autoplace_settings.entity then
    for n in pairs(mg.autoplace_settings.entity.settings or {}) do out.nauvis_autoplace[#out.nauvis_autoplace + 1] = n end
  end
  -- Core mining yields one fragment per planet (Space Exploration).
  local ok, z = pcall(function() return remote.call("space-exploration", "get_zone_from_name", { zone_name = "Nauvis" }) end)
  if ok and z then out.nauvis_core_fragment = z.fragment_name end
  helpers.write_file("fbpg-resources.json", helpers.table_to_json(out))
end

script.on_event(defines.events.on_tick, function(e)
  if e.tick >= 3 and not storage.done then
    storage.done = true
    probe()
  end
end)
