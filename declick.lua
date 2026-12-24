-- pw-declick: place the filter in front of EasyEffects.
-- EasyEffects 8.2.9 and newer mark their input with node.link-group, so WirePlumber does not place
-- smart filters in front of it. If pw-declick is not running, this rule changes nothing.
-- Recording from an output (OBS and the like) is moved from the filter back to the output itself:
-- EasyEffects plays to the device past the filter, so the filter would only give silence.
-- WirePlumber 0.5 and the next version (0.5.80 and newer) have different functions for this, hence two hooks.

log = Log.open_topic ("s-linking")

-- The name of the output that the stream should get instead of its target, nil to leave it as it is
local function find_wanted (is_input, name, target_name)
  if is_input then
    if target_name:sub (1, 8) ~= "declick_" then
      return nil
    end
    local wanted = target_name:sub (9)
    return wanted == "easyeffects" and "easyeffects_sink" or wanted
  end
  if target_name ~= "easyeffects_sink" or
      name:sub (1, 8) == "declick_" or name:sub (1, 3) == "ee_" then
    return nil
  end
  return "declick_easyeffects"
end

if StreamLinkManager ~= nil then        -- the next version

stream_utils = require ("stream-utils")

SimpleEventHook {
  name = "linking/declick-before-easyeffects",
  after = "linking/get-filter-from-target",
  before = "linking/prepare-stream-link",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-target" },
    },
  },
  -- A stream that must not be moved needs no check here: this version keeps its old link by itself
  execute = function (event)
    local stream = event:get_subject ()
    local target = event:get_data ("target")
    if target == nil then
      return
    end

    local target_name = target:get_property ("node.name") or ""
    local wanted = find_wanted (stream:get_direction () == Direction.INPUT,
        stream:get_property ("node.name") or "", target_name)
    if wanted == nil then
      return
    end

    local stream_om = event:get_source ():call ("get-object-manager", "stream")
    for filter in stream_om:iterate { type = "Stream" } do
      if filter:get_property ("node.name") == wanted and
          stream_utils.can_link (stream, filter, stream_om) and
          stream:is_compatible (filter) then
        log:info (stream, "... pw-declick: " .. target_name .. " -> " .. wanted)
        event:set_data ("target", filter)
        return
      end
    end
  end
}:register ()

else    -- WirePlumber 0.5

lutils = require ("linking-utils")

SimpleEventHook {
  name = "linking/declick-before-easyeffects",
  after = "linking/get-filter-from-target",
  before = "linking/prepare-link",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-target" },
    },
  },
  execute = function (event)
    local source, om, si, si_props, si_flags, target =
        lutils:unwrap_select_target_event (event)

    if target == nil then
      return
    end
    -- A stream that must not be moved stays where it is. WirePlumber keeps its old link and
    -- would add one through the filter: the sound would play twice.
    if si_flags.peer_id and si_flags.peer_id ~= target.id and
        si_props ["node.dont-reconnect"] == "true" then
      local peer = om:lookup {
        type = "SiLinkable",
        Constraint { "id", "=", si_flags.peer_id, type = "gobject" },
      }
      if peer ~= nil then
        event:set_data ("target", peer)
        return
      end
    end

    local target_name = target.properties ["node.name"] or ""
    local wanted = find_wanted (si_props ["item.node.direction"] == "input",
        si_props ["node.name"] or "", target_name)
    if wanted == nil then
      return
    end

    local filter = om:lookup {
      type = "SiLinkable",
      Constraint { "node.name", "=", wanted },
    }
    if filter == nil or not lutils.canLink (si_props, filter) then
      return
    end
    local compatible, can_passthrough = lutils.checkPassthroughCompatibility (si, filter)
    if not compatible then
      return
    end

    log:info (si, "... pw-declick: " .. target_name .. " -> " .. wanted)
    si_flags.can_passthrough = can_passthrough
    event:set_data ("target", filter)
  end
}:register ()

end
