use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

pub const GATEWAY_EFFORTS: &[&str] = &["max", "xhigh", "high", "medium", "low", "minimal", "none"];
pub const LEVELS: &[&str] = &["off", "minimal", "low", "medium", "high", "xhigh", "max"];
pub const BYO_DEFAULT_LEVELS: &[&str] = &["minimal", "low", "medium", "high"];

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
pub struct OpenRouterReasoning {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mandatory: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default_enabled: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub supported_efforts: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default_effort: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub supports_max_tokens: Option<bool>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
pub struct ReasoningFacts {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reasoning: Option<OpenRouterReasoning>,
    #[serde(default)]
    pub param: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReasoningKind {
    None,
    Router,
    Always,
    Fixed,
    Levels,
    Unknown,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReasoningSource {
    OpenRouter,
    OpenRouterSnapshot,
    Declared,
    Harness,
    None,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ReasoningSpec {
    pub kind: ReasoningKind,
    pub source: ReasoningSource,
    pub levels: Vec<String>,
    pub wire: Option<BTreeMap<String, String>>,
    pub default_level: String,
    pub model_default: Option<String>,
    pub mandatory: bool,
    pub levels_declared: bool,
}

pub fn level_of(effort: &str) -> String {
    if effort == "none" {
        "off".to_string()
    } else {
        effort.to_string()
    }
}

pub fn effort_of(level: &str) -> String {
    if level == "off" {
        "none".to_string()
    } else {
        level.to_string()
    }
}

pub fn facts_of(reasoning: Option<OpenRouterReasoning>, supported_params: &[String]) -> ReasoningFacts {
    let param = supported_params
        .iter()
        .any(|p| p == "reasoning" || p == "include_reasoning" || p == "reasoning_effort");
    ReasoningFacts { reasoning, param }
}

fn fixed_spec(r: &OpenRouterReasoning, source: ReasoningSource) -> ReasoningSpec {
    let mandatory = r.mandatory == Some(true);
    let model_default = if mandatory {
        Some("always on".to_string())
    } else if r.default_enabled == Some(true) {
        Some("on".to_string())
    } else if r.default_enabled == Some(false) {
        Some("off".to_string())
    } else {
        None
    };
    ReasoningSpec {
        kind: if mandatory {
            ReasoningKind::Always
        } else {
            ReasoningKind::Fixed
        },
        source,
        levels: Vec::new(),
        wire: None,
        default_level: String::new(),
        model_default,
        mandatory,
        levels_declared: false,
    }
}

pub fn spec_from_openrouter(f: Option<&ReasoningFacts>, source: ReasoningSource) -> ReasoningSpec {
    let Some(f) = f else {
        return ReasoningSpec {
            kind: ReasoningKind::Unknown,
            source: ReasoningSource::None,
            levels: Vec::new(),
            wire: None,
            default_level: String::new(),
            model_default: None,
            mandatory: false,
            levels_declared: false,
        };
    };
    let Some(r) = &f.reasoning else {
        return ReasoningSpec {
            kind: if f.param {
                ReasoningKind::Router
            } else {
                ReasoningKind::None
            },
            source,
            levels: Vec::new(),
            wire: None,
            default_level: String::new(),
            model_default: None,
            mandatory: false,
            levels_declared: false,
        };
    };
    let mandatory = r.mandatory == Some(true);
    let on = r.default_enabled != Some(false);
    let Some(raw_efforts) = &r.supported_efforts else {
        return fixed_spec(r, source);
    };
    let efforts: Vec<String> = raw_efforts
        .iter()
        .filter(|e| GATEWAY_EFFORTS.contains(&e.as_str()))
        .cloned()
        .collect();
    let can_off = efforts.iter().any(|e| e == "none") && !mandatory;
    let levels: Vec<String> = LEVELS
        .iter()
        .filter(|&&l| {
            if l == "off" {
                can_off
            } else {
                efforts.iter().any(|e| e == l)
            }
        })
        .map(|s| (*s).to_string())
        .collect();
    if !levels.iter().any(|l| l != "off") {
        return fixed_spec(r, source);
    }
    let mut wire = BTreeMap::new();
    for l in &levels {
        wire.insert(l.clone(), effort_of(l));
    }
    let model_default = if !on || r.default_effort.as_deref() == Some("none") {
        Some("off".to_string())
    } else if let Some(de) = &r.default_effort {
        if efforts.iter().any(|e| e == de) {
            Some(level_of(de))
        } else {
            None
        }
    } else {
        None
    };
    let default_level = if can_off {
        model_default.clone().unwrap_or_else(|| "off".to_string())
    } else {
        String::new()
    };
    ReasoningSpec {
        kind: ReasoningKind::Levels,
        source,
        levels,
        wire: Some(wire),
        default_level,
        model_default,
        mandatory,
        levels_declared: false,
    }
}

pub fn spec_from_declared(declared: bool, declared_levels: Option<&[String]>) -> ReasoningSpec {
    if !declared {
        return ReasoningSpec {
            kind: ReasoningKind::None,
            source: ReasoningSource::Declared,
            levels: Vec::new(),
            wire: None,
            default_level: String::new(),
            model_default: None,
            mandatory: false,
            levels_declared: false,
        };
    }
    let picked: Vec<&str> = match declared_levels {
        Some(ls) if !ls.is_empty() => ls.iter().map(|s| s.as_str()).collect(),
        _ => BYO_DEFAULT_LEVELS.to_vec(),
    };
    let levels: Vec<String> = LEVELS
        .iter()
        .filter(|&&l| l != "off" && picked.contains(&l))
        .map(|s| (*s).to_string())
        .collect();
    let mut wire = BTreeMap::new();
    for l in &levels {
        wire.insert(l.clone(), l.clone());
    }
    ReasoningSpec {
        kind: ReasoningKind::Levels,
        source: ReasoningSource::Declared,
        levels,
        wire: Some(wire),
        default_level: String::new(),
        model_default: None,
        mandatory: false,
        levels_declared: declared_levels.is_some_and(|ls| !ls.is_empty()),
    }
}

pub fn resolve_level(spec: &ReasoningSpec, requested: &str) -> Result<String, String> {
    if requested.is_empty() {
        return Ok(spec.default_level.clone());
    }
    if spec.kind == ReasoningKind::Unknown && spec.source == ReasoningSource::Harness {
        return Ok(requested.to_string());
    }
    if spec.kind != ReasoningKind::Levels {
        return Err(format!("takes no reasoning effort ({})", describe_spec(spec)));
    }
    if !spec.levels.iter().any(|l| l == requested) {
        let m = if spec.mandatory {
            " (reasoning cannot be turned off)"
        } else {
            ""
        };
        return Err(format!("takes {}{m}", spec.levels.join(" | ")));
    }
    Ok(requested.to_string())
}

pub fn describe_spec(spec: &ReasoningSpec) -> String {
    let from = if spec.source == ReasoningSource::OpenRouterSnapshot {
        " (OpenRouter, recorded 2026-10-24)"
    } else {
        ""
    };
    match spec.kind {
        ReasoningKind::None => {
            if spec.source == ReasoningSource::Declared {
                "not declared as a reasoning model, so no effort is sent (bscode providers reasoning <name> <model> to declare it)".to_string()
            } else {
                format!("no reasoning on OpenRouter{from}")
            }
        }
        ReasoningKind::Router => "a router: the routed model decides; no effort sent".to_string(),
        ReasoningKind::Always => {
            format!("always reasons; OpenRouter offers no effort levels for it{from}")
        }
        ReasoningKind::Fixed => {
            let d = spec
                .model_default
                .as_deref()
                .map(|m| format!("reasoning {m} by default"))
                .unwrap_or_else(|| "reasoning as the model defaults".to_string());
            format!("{d}; OpenRouter offers no effort levels for it{from}")
        }
        ReasoningKind::Levels => {
            let md = spec
                .model_default
                .as_deref()
                .map(|m| format!(" (model default {m})"))
                .unwrap_or_default();
            let src = if spec.source == ReasoningSource::Declared {
                if spec.levels_declared {
                    " (as you declared)"
                } else {
                    " (you marked it as reasoning: OpenAI-style reasoning_effort; name its levels with --levels)"
                }
            } else {
                from
            };
            format!("effort {}{md}{src}", spec.levels.join(" | "))
        }
        ReasoningKind::Unknown => {
            if spec.source == ReasoningSource::Harness {
                "levels from the harness provider profile".to_string()
            } else {
                "reasoning unknown (not in OpenRouter's model list cache); no effort sent".to_string()
            }
        }
    }
}

pub fn short_label(spec: &ReasoningSpec) -> String {
    match spec.kind {
        ReasoningKind::None => String::new(),
        ReasoningKind::Router => "router".to_string(),
        ReasoningKind::Always => "reasons (no effort levels)".to_string(),
        ReasoningKind::Fixed => format!(
            "reasoning{} (no effort levels)",
            spec.model_default
                .as_deref()
                .map(|m| format!(" {m}"))
                .unwrap_or_default()
        ),
        ReasoningKind::Levels => format!("effort {}", spec.levels.join("|")),
        ReasoningKind::Unknown => {
            if spec.source == ReasoningSource::Harness {
                String::new()
            } else {
                "reasoning ?".to_string()
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn openrouter_levels_and_resolve() {
        let f = ReasoningFacts {
            reasoning: Some(OpenRouterReasoning {
                mandatory: Some(false),
                default_enabled: Some(true),
                supported_efforts: Some(vec!["high".into(), "medium".into(), "none".into()]),
                default_effort: Some("high".into()),
                supports_max_tokens: None,
            }),
            param: true,
        };
        let spec = spec_from_openrouter(Some(&f), ReasoningSource::OpenRouter);
        assert_eq!(spec.kind, ReasoningKind::Levels);
        assert_eq!(spec.levels, vec!["off", "medium", "high"]);
        assert_eq!(spec.default_level, "high");
        assert_eq!(resolve_level(&spec, "medium").unwrap(), "medium");
        assert!(resolve_level(&spec, "max").is_err());
    }
}
