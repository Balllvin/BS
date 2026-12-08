use crate::config::{BsConfig, SubagentModelConfig};
use crate::models::{reasoning_for, split_target, wire_model, ModelTarget};
use crate::reasoning::{ReasoningKind, ReasoningSource};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;

pub const MAX_TOOLS: usize = 16;

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ChildRoute {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub provider: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub model: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reasoning_effort: Option<String>,
}

impl ChildRoute {
    pub fn is_empty(&self) -> bool {
        self.provider.is_none() && self.model.is_none() && self.reasoning_effort.is_none()
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentTool {
    pub tool_name: String,
    pub model_option: String,
    pub effort_option: String,
    pub route: ChildRoute,
    pub note: String,
    pub label: String,
    #[serde(default)]
    pub no_effort: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub levels: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default_effort: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct AllowedTarget {
    pub provider: String,
    pub model: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub levels: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default_effort: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentPlan {
    pub tools: Vec<SubagentTool>,
    pub pinned: bool,
    pub inherit_effort: bool,
    pub solo: bool,
    pub child_cap: usize,
    pub allowed: Vec<AllowedTarget>,
    pub skipped: Vec<String>,
}

/// Live-child cap: `max_subagents` (default 40), tightened to `max_agents - 1` when `max_agents > 0`.
/// Returns at least 1 as a schema floor; use `solo_agent(cfg)` to check whether delegation is off.
pub fn child_agent_cap(cfg: &BsConfig) -> usize {
    let subagents = if cfg.max_subagents == 0 {
        40
    } else {
        cfg.max_subagents
    }
    .max(1);
    if cfg.max_agents > 0 {
        subagents.min(cfg.max_agents.saturating_sub(1)).max(1)
    } else {
        subagents
    }
}

/// True when `max_agents == 1` (session is capped at the main agent; no delegation tools).
pub fn solo_agent(cfg: &BsConfig) -> bool {
    cfg.max_agents == 1
}

/// Whether another subagent may be spawned given `active_subagents` currently running.
pub fn can_delegate(cfg: &BsConfig, active_subagents: usize) -> bool {
    !solo_agent(cfg) && active_subagents < child_agent_cap(cfg)
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RefCheck {
    pub error: Option<String>,
    pub warn: Option<String>,
}

/// Validate a subagent model reference (`model` or `provider:model`) against `cfg`.
pub fn subagent_ref_problem(reference: &str, cfg: &BsConfig) -> RefCheck {
    let mut provider = cfg.provider.as_str();
    let mut model = reference;
    if let Some((p, rest)) = reference.split_once(':') {
        if !p.contains('/') && (p == "openrouter" || cfg.providers.contains_key(p)) {
            provider = p;
            model = rest;
        } else if !p.contains('/')
            && !matches!(
                rest,
                "free" | "nitro" | "floor" | "exacto" | "online" | "thinking" | "beta" | "extended"
            )
        {
            let mut known = vec!["openrouter"];
            known.extend(cfg.providers.keys().map(String::as_str));
            return RefCheck {
                error: Some(format!(
                    "{reference}: unknown provider \"{p}\" (known: {})",
                    known.join(", ")
                )),
                warn: None,
            };
        }
    }
    if model.is_empty() {
        return RefCheck {
            error: Some(format!("{reference}: no model id after the provider")),
            warn: None,
        };
    }
    if provider == "openrouter" {
        let base = model.split(':').next().unwrap_or("");
        if !base.contains('/') {
            return RefCheck {
                error: Some(format!(
                    "{reference}: not an OpenRouter model id (they look like vendor/model, e.g. deepseek/deepseek-v4-flash)"
                )),
                warn: None,
            };
        }
        return RefCheck::default();
    }
    let Some(pc) = cfg.providers.get(provider) else {
        return RefCheck {
            error: Some(format!("{reference}: provider {provider} is not configured")),
            warn: None,
        };
    };
    let in_models = pc.models.iter().any(|m| m == model);
    let in_fallbacks = pc
        .fallback_models
        .as_ref()
        .is_some_and(|fb| fb.iter().any(|m| m == model));
    if !in_models && !in_fallbacks {
        if !pc.models.is_empty() {
            let preview: Vec<&str> = pc.models.iter().take(12).map(String::as_str).collect();
            let suffix = if pc.models.len() > 12 { ", …" } else { "" };
            return RefCheck {
                error: Some(format!(
                    "{reference}: {provider} has no model {model} (its models: {}{suffix})",
                    preview.join(", ")
                )),
                warn: None,
            };
        }
        return RefCheck {
            error: None,
            warn: Some(format!(
                "{reference}: {provider} has no model list, so {model} cannot be checked; it is sent as typed"
            )),
        };
    }
    RefCheck::default()
}

pub fn subagent_model_problems(sm: &SubagentModelConfig, cfg: &BsConfig) -> (Vec<String>, Vec<String>) {
    let refs: Vec<&str> = match sm.mode.as_str() {
        "fixed" => vec![sm.model.as_deref().unwrap_or("")],
        "options" => sm
            .options
            .as_deref()
            .unwrap_or(&[])
            .iter()
            .map(|o| o.model.as_str())
            .collect(),
        _ => Vec::new(),
    };
    let mut errors = Vec::new();
    let mut warnings = Vec::new();
    for r in refs {
        let p = subagent_ref_problem(r, cfg);
        if let Some(e) = p.error {
            errors.push(e);
        }
        if let Some(w) = p.warn {
            warnings.push(w);
        }
    }
    (errors, warnings)
}

#[derive(Clone, Debug)]
struct ModelFacts {
    levels: Option<Vec<String>>,
    default_effort: Option<String>,
    no_effort: bool,
}

fn facts_of(provider: &str, model: &str, cfg: &BsConfig) -> ModelFacts {
    let spec = reasoning_for(provider, model, cfg);
    if spec.kind == ReasoningKind::Unknown && spec.source == ReasoningSource::Harness {
        return ModelFacts {
            levels: None,
            default_effort: None,
            no_effort: false,
        };
    }
    let no_effort = spec.levels.is_empty();
    ModelFacts {
        levels: Some(spec.levels),
        default_effort: Some(spec.default_level),
        no_effort,
    }
}

fn target_route(spec: &str, cfg: &BsConfig) -> (ModelTarget, ChildRoute) {
    let t = split_target(spec, cfg);
    let wired = wire_model(&t.provider, &t.model, &cfg.model_variant);
    let route = ChildRoute {
        provider: Some(t.provider.clone()),
        model: Some(wired),
        reasoning_effort: None,
    };
    (t, route)
}

#[derive(Clone, Debug)]
struct ModelRow {
    name: String,
    route: ChildRoute,
    note: String,
    label: String,
    facts: ModelFacts,
}

impl ModelRow {
    fn why(&self) -> String {
        match &self.facts.levels {
            Some(ls) if !ls.is_empty() => format!("{} takes {}", self.label, ls.join(" | ")),
            _ => format!("{} takes no reasoning effort", self.label),
        }
    }
}

#[derive(Clone, Debug)]
struct EffortRow {
    name: String,
    effort: Option<String>,
    note: String,
    label: String,
}

/// Compute the subagent delegation plan for `cfg`.
/// Returns an empty tool list with `solo = true` when `max_agents == 1`.
pub fn subagent_plan(cfg: &BsConfig) -> Result<SubagentPlan, String> {
    let sm = &cfg.subagent_model;
    let se = &cfg.subagent_effort;
    let pinned = sm.mode == "inherit" && se.mode == "inherit";
    let inherit_effort = se.mode == "inherit";

    if solo_agent(cfg) {
        return Ok(SubagentPlan {
            tools: Vec::new(),
            pinned,
            inherit_effort,
            solo: true,
            child_cap: 0,
            allowed: Vec::new(),
            skipped: Vec::new(),
        });
    }

    let parent_facts = facts_of(&cfg.provider, &cfg.model, cfg);
    let mut models: Vec<ModelRow> = Vec::new();
    let mut allowed: Vec<AllowedTarget> = Vec::new();

    if sm.mode == "fixed" {
        if let Some(fixed_model) = sm.model.as_deref().filter(|s| !s.is_empty()) {
            let (t, route) = target_route(fixed_model, cfg);
            let model_str = route.model.clone().unwrap_or_default();
            let facts = facts_of(&t.provider, &t.model, cfg);
            let label = format!("{}:{}", t.provider, model_str);
            allowed.push(AllowedTarget {
                provider: t.provider,
                model: model_str,
                levels: facts.levels.clone(),
                default_effort: facts.default_effort.clone(),
            });
            models.push(ModelRow {
                name: String::new(),
                route,
                note: String::new(),
                label,
                facts,
            });
        } else {
            models.push(ModelRow {
                name: String::new(),
                route: ChildRoute::default(),
                note: String::new(),
                label: "same model as you".to_string(),
                facts: parent_facts,
            });
        }
    } else if sm.mode == "options" {
        let opts = sm.options.as_deref().unwrap_or(&[]);
        if opts.is_empty() {
            return Err("subagent_model is \"options\" but no options are set (subagent_model_options)".to_string());
        }
        models.push(ModelRow {
            name: String::new(),
            route: ChildRoute::default(),
            note: String::new(),
            label: "same model as you".to_string(),
            facts: parent_facts,
        });
        for o in opts {
            let (t, route) = target_route(&o.model, cfg);
            let model_str = route.model.clone().unwrap_or_default();
            let facts = facts_of(&t.provider, &t.model, cfg);
            let label = format!("{}:{}", t.provider, model_str);
            allowed.push(AllowedTarget {
                provider: t.provider,
                model: model_str,
                levels: facts.levels.clone(),
                default_effort: facts.default_effort.clone(),
            });
            models.push(ModelRow {
                name: o.name.clone(),
                route,
                note: o.note.clone(),
                label,
                facts,
            });
        }
    } else {
        models.push(ModelRow {
            name: String::new(),
            route: ChildRoute::default(),
            note: String::new(),
            label: "same model as you".to_string(),
            facts: parent_facts,
        });
    }

    let mut efforts: Vec<EffortRow> = Vec::new();
    if se.mode == "fixed" {
        if let Some(fixed_effort) = se.effort.as_deref().filter(|s| !s.is_empty()) {
            efforts.push(EffortRow {
                name: String::new(),
                effort: Some(fixed_effort.to_string()),
                note: String::new(),
                label: format!("effort {fixed_effort}"),
            });
        } else {
            efforts.push(EffortRow {
                name: String::new(),
                effort: None,
                note: String::new(),
                label: "your effort".to_string(),
            });
        }
    } else if se.mode == "options" {
        let opts = se.options.as_deref().unwrap_or(&[]);
        if opts.is_empty() {
            return Err("subagent_effort is \"options\" but no options are set (subagent_effort_options)".to_string());
        }
        efforts.push(EffortRow {
            name: String::new(),
            effort: None,
            note: String::new(),
            label: "your effort".to_string(),
        });
        for o in opts {
            efforts.push(EffortRow {
                name: o.name.clone(),
                effort: Some(o.effort.clone()),
                note: o.note.clone(),
                label: format!("effort {}", o.effort),
            });
        }
    } else {
        efforts.push(EffortRow {
            name: String::new(),
            effort: None,
            note: String::new(),
            label: "your effort".to_string(),
        });
    }

    let options_mode = sm.mode == "options" || se.mode == "options";
    let mut tools: Vec<SubagentTool> = Vec::new();
    let mut skipped: Vec<String> = Vec::new();

    for m in &models {
        for e in &efforts {
            if let Some(ref req_effort) = e.effort {
                if let Some(ref levels) = m.facts.levels {
                    if !levels.iter().any(|l| l == req_effort) {
                        if !e.name.is_empty() {
                            let mut parts = vec!["subagent"];
                            if !m.name.is_empty() {
                                parts.push(&m.name);
                            }
                            parts.push(&e.name);
                            skipped.push(format!("{} ({})", parts.join("_"), m.why()));
                            continue;
                        }
                        let reason = if levels.is_empty() {
                            "it takes no reasoning effort".to_string()
                        } else {
                            format!("it takes {}", levels.join(" | "))
                        };
                        if m.name.is_empty() && options_mode {
                            skipped.push(format!("effort {req_effort} for {} ({reason})", m.label));
                            continue;
                        }
                        let dflt = if !levels.is_empty() {
                            match m.facts.default_effort.as_deref() {
                                Some(d) if !d.is_empty() => format!("its default effort {d}"),
                                _ => "its default effort".to_string(),
                            }
                        } else {
                            "no effort (model takes none)".to_string()
                        };
                        tools.push(SubagentTool {
                            tool_name: if m.name.is_empty() {
                                "subagent".to_string()
                            } else {
                                format!("subagent_{}", m.name)
                            },
                            model_option: m.name.clone(),
                            effort_option: String::new(),
                            route: m.route.clone(),
                            note: if m.note.is_empty() {
                                String::new()
                            } else {
                                format!("model {}: {}", m.label, m.note)
                            },
                            label: format!("{} · {dflt}", m.label),
                            no_effort: m.facts.no_effort,
                            levels: m.facts.levels.clone(),
                            default_effort: m.facts.default_effort.clone(),
                        });
                        skipped.push(format!("effort {req_effort} for {} ({reason})", m.label));
                        continue;
                    }
                }
            }

            let mut parts: Vec<&str> = Vec::new();
            if !m.name.is_empty() {
                parts.push(&m.name);
            }
            if !e.name.is_empty() {
                parts.push(&e.name);
            }
            if parts.is_empty() && options_mode {
                continue;
            }

            let mut route = m.route.clone();
            if let Some(ref eff) = e.effort {
                route.reasoning_effort = Some(eff.clone());
            }
            let mut note_parts: Vec<String> = Vec::new();
            if !m.note.is_empty() {
                note_parts.push(format!("model {}: {}", m.label, m.note));
            }
            if !e.note.is_empty() {
                note_parts.push(format!("{}: {}", e.label, e.note));
            }
            let eff_label = if e.effort.is_some() || !m.facts.no_effort {
                e.label.as_str()
            } else {
                "no effort (model takes none)"
            };
            let tool_name = if parts.is_empty() {
                "subagent".to_string()
            } else {
                format!("subagent_{}", parts.join("_"))
            };
            tools.push(SubagentTool {
                tool_name,
                model_option: m.name.clone(),
                effort_option: e.name.clone(),
                route,
                note: note_parts.join("; "),
                label: format!("{} · {eff_label}", m.label),
                no_effort: m.facts.no_effort,
                levels: m.facts.levels.clone(),
                default_effort: m.facts.default_effort.clone(),
            });
        }
    }

    if tools.is_empty() {
        let detail = if skipped.is_empty() {
            "empty setup".to_string()
        } else {
            skipped.join("; ")
        };
        return Err(format!("no subagent tool left: {detail}"));
    }
    if tools.len() > MAX_TOOLS {
        return Err(format!(
            "{} subagent tools (model options × effort options); keep it at {MAX_TOOLS} or fewer",
            tools.len()
        ));
    }

    Ok(SubagentPlan {
        tools,
        pinned,
        inherit_effort,
        solo: false,
        child_cap: child_agent_cap(cfg),
        allowed,
        skipped,
    })
}

/// The description suffix the parent sees on one delegation tool.
pub fn tool_note(tool: &SubagentTool, plan: &SubagentPlan) -> String {
    let base = format!(
        " [BS subagent setup] This tool runs the child on: {}.",
        tool.label
    );
    if plan.tools.len() == 1 {
        return format!(
            "{base} This is the user's BS setting; do not try to pick another model."
        );
    }
    let others: Vec<String> = plan
        .tools
        .iter()
        .filter(|x| x.tool_name != tool.tool_name && !x.note.is_empty())
        .map(|x| format!("{} ({})", x.tool_name, x.note))
        .collect();
    let use_when = if !tool.note.is_empty() {
        format!(" Use it when: {}.", tool.note)
    } else {
        " Use it when no other subagent_* option fits the task.".to_string()
    };
    let other_str = if others.is_empty() {
        String::new()
    } else {
        format!(
            " Other options: {}. Pick the tool whose note matches the task.",
            others.join("; ")
        )
    };
    format!("{base}{use_when}{other_str}")
}

fn plain_route(plan: &SubagentPlan) -> Option<ChildRoute> {
    let plain = plan
        .tools
        .iter()
        .find(|t| t.tool_name == "subagent")
        .map(|t| t.route.clone());
    let no_model_opt = plan
        .tools
        .iter()
        .find(|t| t.model_option.is_empty())
        .map(|t| ChildRoute {
            provider: t.route.provider.clone(),
            model: t.route.model.clone(),
            reasoning_effort: None,
        });
    let r = plain.or(no_model_opt)?;
    if r.model.is_some() || r.reasoning_effort.is_some() {
        Some(r)
    } else {
        None
    }
}

fn plain_facts(plan: &SubagentPlan) -> Option<Value> {
    let t = plan
        .tools
        .iter()
        .find(|x| x.tool_name == "subagent")
        .or_else(|| plan.tools.iter().find(|x| x.model_option.is_empty()))?;
    let levels = t.levels.as_ref()?;
    Some(json!({
        "levels": levels,
        "defaultEffort": t.default_effort.as_deref().unwrap_or(""),
    }))
}

/// JSON payload matching `BS_SUBAGENTS` for hook/runtime consumers.
pub fn hook_payload(plan: &SubagentPlan) -> String {
    let mut tools_map = BTreeMap::new();
    for t in &plan.tools {
        let mut entry = serde_json::Map::new();
        entry.insert("note".to_string(), Value::String(tool_note(t, plan)));
        entry.insert(
            "route".to_string(),
            serde_json::to_value(&t.route).unwrap_or(Value::Null),
        );
        entry.insert("label".to_string(), Value::String(t.label.clone()));
        if t.no_effort {
            entry.insert("noEffort".to_string(), Value::Bool(true));
        }
        if let Some(ref levels) = t.levels {
            entry.insert("levels".to_string(), json!(levels));
            entry.insert(
                "defaultEffort".to_string(),
                Value::String(t.default_effort.as_deref().unwrap_or("").to_string()),
            );
        }
        tools_map.insert(t.tool_name.clone(), Value::Object(entry));
    }
    let mut root = serde_json::Map::new();
    root.insert("inheritEffort".to_string(), Value::Bool(plan.inherit_effort));
    root.insert("tools".to_string(), json!(tools_map));
    if let Some(fixed) = plain_route(plan) {
        root.insert(
            "fixed".to_string(),
            serde_json::to_value(fixed).unwrap_or(Value::Null),
        );
    }
    if let Some(ff) = plain_facts(plan) {
        root.insert("fixedFacts".to_string(), ff);
    }
    root.insert(
        "allowed".to_string(),
        serde_json::to_value(&plan.allowed).unwrap_or(Value::Null),
    );
    Value::Object(root).to_string()
}

/// Resolve the effective child `(provider, model, reasoning_effort)` for a native subagent invocation.
pub fn resolve_child_route(
    plan: &SubagentPlan,
    tool_name: &str,
    parent_provider: &str,
    parent_model: &str,
    parent_effort: &str,
) -> Result<ChildRoute, String> {
    if plan.solo {
        return Err("delegation is disabled (max_agents == 1)".to_string());
    }
    let tool = plan
        .tools
        .iter()
        .find(|t| t.tool_name == tool_name)
        .ok_or_else(|| format!("unknown subagent tool: {tool_name}"))?;

    let provider = tool
        .route
        .provider
        .clone()
        .unwrap_or_else(|| parent_provider.to_string());
    let model = tool
        .route
        .model
        .clone()
        .unwrap_or_else(|| parent_model.to_string());

    let reasoning_effort = if tool.no_effort {
        None
    } else if let Some(ref eff) = tool.route.reasoning_effort {
        Some(eff.clone())
    } else if plan.inherit_effort && !parent_effort.is_empty() {
        let fits = tool
            .levels
            .as_ref()
            .is_none_or(|ls| ls.iter().any(|l| l == parent_effort));
        if fits {
            Some(parent_effort.to_string())
        } else {
            tool.default_effort.clone().filter(|s| !s.is_empty())
        }
    } else {
        tool.default_effort.clone().filter(|s| !s.is_empty())
    };

    Ok(ChildRoute {
        provider: Some(provider),
        model: Some(model),
        reasoning_effort,
    })
}

/// One line per tool, for `bscode config`, `/subagents`, and `inspect`.
pub fn describe_plan(plan: &SubagentPlan) -> Vec<String> {
    if plan.solo {
        return vec!["(solo mode: max_agents=1, delegation disabled)".to_string()];
    }
    let mut out: Vec<String> = plan
        .tools
        .iter()
        .map(|t| {
            let suffix = if t.note.is_empty() {
                String::new()
            } else {
                format!("  — {}", t.note)
            };
            format!("{:<24} {}{suffix}", t.tool_name, t.label)
        })
        .collect();
    for s in &plan.skipped {
        out.push(format!("(left out: {s})"));
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{ProviderConfig, SubagentEffortOption, SubagentModelOption};

    fn base_cfg() -> BsConfig {
        let mut cfg = BsConfig::default();
        cfg.provider = "openrouter".into();
        cfg.model = "nvidia/nemotron-3-ultra-550b-a55b:free".into();
        cfg
    }

    #[test]
    fn plan_inherit_is_single_pinned_tool() {
        let cfg = base_cfg();
        let plan = subagent_plan(&cfg).unwrap();
        assert!(plan.pinned);
        assert!(plan.inherit_effort);
        assert!(!plan.solo);
        assert_eq!(plan.child_cap, 40);
        assert_eq!(plan.tools.len(), 1);
        assert_eq!(plan.tools[0].tool_name, "subagent");
        assert!(plan.tools[0].route.is_empty());

        let resolved = resolve_child_route(
            &plan,
            "subagent",
            "openrouter",
            "nvidia/nemotron-3-ultra-550b-a55b:free",
            "medium",
        )
        .unwrap();
        assert_eq!(resolved.reasoning_effort.as_deref(), Some("medium"));
    }

    #[test]
    fn plan_fixed_model_and_effort_applies_variant_and_levels() {
        let mut cfg = base_cfg();
        cfg.model_variant = "nitro".into();
        cfg.providers.insert(
            "custom".into(),
            ProviderConfig {
                base_url: "http://127.0.0.1:8080/v1".into(),
                models: vec!["fast-coder".into()],
                reasoning: Some(vec!["fast-coder".into()]),
                reasoning_levels: Some(BTreeMap::from([(
                    "fast-coder".into(),
                    vec!["low".into(), "high".into()],
                )])),
                ..Default::default()
            },
        );
        cfg.subagent_model = SubagentModelConfig {
            mode: "fixed".into(),
            model: Some("custom:fast-coder".into()),
            options: None,
        };
        cfg.subagent_effort.mode = "fixed".into();
        cfg.subagent_effort.effort = Some("low".into());

        let plan = subagent_plan(&cfg).unwrap();
        assert!(!plan.pinned);
        assert!(!plan.inherit_effort);
        assert_eq!(plan.tools.len(), 1);
        assert_eq!(plan.tools[0].tool_name, "subagent");
        assert_eq!(plan.tools[0].route.provider.as_deref(), Some("custom"));
        assert_eq!(plan.tools[0].route.model.as_deref(), Some("fast-coder"));
        assert_eq!(plan.tools[0].route.reasoning_effort.as_deref(), Some("low"));
        assert_eq!(plan.allowed.len(), 1);
    }

    #[test]
    fn plan_options_creates_named_tools_and_notes() {
        let mut cfg = base_cfg();
        cfg.subagent_model = SubagentModelConfig {
            mode: "options".into(),
            model: None,
            options: Some(vec![
                SubagentModelOption {
                    name: "fast".into(),
                    model: "poolside/laguna-xs-2.1:free".into(),
                    note: "quick lookups".into(),
                },
                SubagentModelOption {
                    name: "deep".into(),
                    model: "nvidia/nemotron-3-ultra-550b-a55b:free".into(),
                    note: "hard bugs".into(),
                },
            ]),
        };

        let plan = subagent_plan(&cfg).unwrap();
        let names: Vec<&str> = plan.tools.iter().map(|t| t.tool_name.as_str()).collect();
        assert_eq!(names, vec!["subagent_fast", "subagent_deep"]);
        assert!(!names.contains(&"subagent"));
        let note = tool_note(&plan.tools[0], &plan);
        assert!(note.contains("quick lookups"));
        assert!(note.contains("subagent_deep"));
    }

    #[test]
    fn plan_effort_filtering_drops_unsupported_levels() {
        let mut cfg = base_cfg();
        // poolside/laguna-s-2.1:free has fixed/default-on reasoning (no discrete effort levels)
        cfg.model = "poolside/laguna-s-2.1:free".into();
        cfg.subagent_effort.mode = "options".into();
        cfg.subagent_effort.options = Some(vec![
            SubagentEffortOption {
                name: "quick".into(),
                effort: "low".into(),
                note: "simple tasks".into(),
            },
        ]);
        let err = subagent_plan(&cfg).unwrap_err();
        assert!(err.contains("no subagent tool left"));

        // With mixed models: one supports `medium`, one takes no effort levels -> only the supported combination survives
        cfg.subagent_model = SubagentModelConfig {
            mode: "options".into(),
            model: None,
            options: Some(vec![
                SubagentModelOption {
                    name: "noeff".into(),
                    model: "poolside/laguna-s-2.1:free".into(),
                    note: "fast".into(),
                },
                SubagentModelOption {
                    name: "ultra".into(),
                    model: "nvidia/nemotron-3-ultra-550b-a55b:free".into(),
                    note: "deep".into(),
                },
            ]),
        };
        cfg.subagent_effort.options = Some(vec![SubagentEffortOption {
            name: "med".into(),
            effort: "medium".into(),
            note: "balanced".into(),
        }]);
        let plan = subagent_plan(&cfg).unwrap();
        let names: Vec<&str> = plan.tools.iter().map(|t| t.tool_name.as_str()).collect();
        assert_eq!(
            names,
            vec!["subagent_noeff", "subagent_ultra", "subagent_ultra_med"]
        );
        assert_eq!(plan.skipped.len(), 2); // base no-name row + subagent_noeff_med

        // Fixed effort on a model that takes none drops the fixed effort and keeps one tool
        cfg.subagent_model = SubagentModelConfig {
            mode: "fixed".into(),
            model: Some("poolside/laguna-s-2.1:free".into()),
            options: None,
        };
        cfg.subagent_effort = crate::config::SubagentEffortConfig {
            mode: "fixed".into(),
            effort: Some("high".into()),
            options: None,
        };
        let fixed_plan = subagent_plan(&cfg).unwrap();
        assert_eq!(fixed_plan.tools.len(), 1);
        assert_eq!(fixed_plan.tools[0].tool_name, "subagent");
        assert!(fixed_plan.tools[0].route.reasoning_effort.is_none());
        assert_eq!(fixed_plan.skipped.len(), 1);
    }

    #[test]
    fn plan_solo_and_max_agents_cap() {
        let mut cfg = base_cfg();
        assert_eq!(child_agent_cap(&cfg), 40);
        assert!(!solo_agent(&cfg));
        assert!(can_delegate(&cfg, 39));
        assert!(!can_delegate(&cfg, 40));

        cfg.max_agents = 10;
        assert_eq!(child_agent_cap(&cfg), 9);

        cfg.max_subagents = 4;
        assert_eq!(child_agent_cap(&cfg), 4);

        cfg.max_agents = 1;
        assert!(solo_agent(&cfg));
        assert_eq!(child_agent_cap(&cfg), 1);
        assert!(!can_delegate(&cfg, 0));

        let plan = subagent_plan(&cfg).unwrap();
        assert!(plan.solo);
        assert!(plan.tools.is_empty());
        assert_eq!(plan.child_cap, 0);
        assert!(resolve_child_route(&plan, "subagent", "openrouter", "m", "").is_err());
    }

    #[test]
    fn hook_payload_and_ref_problem() {
        let mut cfg = base_cfg();
        let plan = subagent_plan(&cfg).unwrap();
        let payload: Value = serde_json::from_str(&hook_payload(&plan)).unwrap();
        assert_eq!(payload["inheritEffort"], Value::Bool(true));
        assert!(payload["tools"]["subagent"]["note"].as_str().unwrap().contains("same model as you"));

        assert!(subagent_ref_problem("badmodel", &cfg).error.is_some());
        assert!(subagent_ref_problem("vendor/model", &cfg).error.is_none());
        cfg.providers.insert("loc".into(), ProviderConfig {
            base_url: "http://127.0.0.1:8080/v1".into(),
            models: vec!["m1".into()],
            ..Default::default()
        });
        assert!(subagent_ref_problem("loc:m1", &cfg).error.is_none());
        assert!(subagent_ref_problem("loc:missing", &cfg).error.is_some());
    }
}
