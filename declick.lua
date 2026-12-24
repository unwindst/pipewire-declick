-- pw-declick: place the filter in front of EasyEffects.
-- EasyEffects 8.2.9 and newer mark their input with node.link-group, so WirePlumber does not place
-- smart filters in front of it. If pw-declick is not running, this rule changes nothing.
-- Recording from an output (OBS and the like) is moved from the filter back to the output itself:
-- EasyEffects plays to the device past the filter, so the filter would only give silence.

lutils = require ("linking-utils")
log = Log.open_topic ("s-linking")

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
    local wanted
    if si_props ["item.node.direction"] == "input" then
      if target_name:sub (1, 8) ~= "declick_" then
        return
      end
      wanted = target_name:sub (9)
      if wanted == "easyeffects" then
        wanted = "easyeffects_sink"
      end
    else
      local name = si_props ["node.name"] or ""
      if target_name ~= "easyeffects_sink" or
          name:sub (1, 8) == "declick_" or name:sub (1, 3) == "ee_" then
        return
      end
      wanted = "declick_easyeffects"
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
