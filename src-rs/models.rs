use crate::config::{BsConfig, DEFAULT_FREE_CHAIN, ROUTING_VARIANTS, paths, write_json_atomic};
use crate::providers::OPENROUTER_BASE;
use crate::reasoning::{
    OpenRouterReasoning, ReasoningFacts, ReasoningSource, ReasoningSpec, facts_of,
    spec_from_declared, spec_from_openrouter,
};
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ModelInfo {
    pub id: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub name: Option<String>,
    pub context_window: usize,
    pub max_tokens: usize,
    #[serde(default)]
    pub vision: bool,
    #[serde(default)]
    pub paid: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModelTarget {
    pub provider: String,
    pub model: String,
}

pub fn curated_free() -> Vec<ModelInfo> {
    vec![
        ModelInfo { id: "poolside/laguna-s-2.1:free".into(), name: Some("Laguna S 2.1 (free)".into()), context_window: 262144, max_tokens: 32768, vision: false, paid: false },
        ModelInfo { id: "recursive/flint-v1.0:free".into(), name: Some("Recursive Flint 1.0 (free)".into()), context_window: 262144, max_tokens: 32768, vision: false, paid: false },
        ModelInfo { id: "nvidia/nemotron-3-ultra-550b-a55b:free".into(), name: Some("Nemotron 3 Ultra (free)".into()), context_window: 1_000_000, max_tokens: 32768, vision: false, paid: false },
        ModelInfo { id: "nvidia/nemotron-3.5-super-vl:free".into(), name: Some("Nemotron 3.5 Super VL (free, vision)".into()), context_window: 1_000_000, max_tokens: 32768, vision: true, paid: false },
        ModelInfo { id: "google/gemma-4-31b-it:free".into(), name: Some("Gemma 4 31B (free, vision)".into()), context_window: 262144, max_tokens: 16384, vision: true, paid: false },
        ModelInfo { id: "poolside/laguna-xs-2.1:free".into(), name: Some("Laguna XS 2.1 (free)".into()), context_window: 262144, max_tokens: 32768, vision: false, paid: false },
        ModelInfo { id: "google/gemma-4-26b-a4b-it:free".into(), name: Some("Gemma 4 26B A4B (free, vision)".into()), context_window: 262144, max_tokens: 16384, vision: true, paid: false },
    ]
}

pub fn curated_deepseek() -> Vec<ModelInfo> {
    vec![
        ModelInfo { id: "deepseek/deepseek-v4-flash".into(), name: Some("DeepSeek V4 Flash (paid)".into()), context_window: 1_048_576, max_tokens: 65536, vision: false, paid: true },
        ModelInfo { id: "deepseek/deepseek-v4-pro".into(), name: Some("DeepSeek V4 Pro (paid)".into()), context_window: 1_048_576, max_tokens: 65536, vision: false, paid: true },
        ModelInfo { id: "deepseek/deepseek-v4.1-flash".into(), name: Some("DeepSeek V4.1 Flash (paid, vision)".into()), context_window: 1_048_576, max_tokens: 65536, vision: true, paid: true },
    ]
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct CachedModelRow {
    pub id: String,
    pub context: usize,
    pub vision: bool,
    pub tools: bool,
    pub free: bool,
    #[serde(default)]
    pub reasoning: Option<ReasoningFacts>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct ModelCache {
    pub at: u64,
    #[serde(default)]
    pub v: Option<u32>,
    pub models: Vec<CachedModelRow>,
}

fn cache_file() -> PathBuf {
    paths().cache.join("openrouter-models.json")
}

pub fn read_model_cache() -> Option<ModelCache> {
    let raw = fs::read_to_string(cache_file()).ok()?;
    serde_json::from_str(&raw).ok()
}

pub fn write_model_cache(models: Vec<CachedModelRow>) -> Result<(), String> {
    let at = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    write_json_atomic(&cache_file(), &ModelCache { at, v: Some(2), models }, 0o600)
}

pub fn catalog_id(id: &str) -> &str {
    let mut x = id;
    loop {
        if let Some(rest) = x
            .strip_suffix(":nitro")
            .or_else(|| x.strip_suffix(":floor"))
            .or_else(|| x.strip_suffix(":exacto"))
            .or_else(|| x.strip_suffix(":online"))
        {
            x = rest;
        } else {
            return x;
        }
    }
}

pub fn variant_of(id: &str) -> Option<&'static str> {
    if id.ends_with(":nitro") {
        Some("nitro")
    } else if id.ends_with(":floor") {
        Some("floor")
    } else if id.ends_with(":exacto") {
        Some("exacto")
    } else {
        None
    }
}

pub fn wire_model(provider: &str, id: &str, variant: &str) -> String {
    if provider != "openrouter" || variant.is_empty() || id.is_empty() {
        return id.to_string();
    }
    let cid = catalog_id(id);
    if cid.ends_with(":free") || variant_of(id).is_some() || cid != id {
        return id.to_string();
    }
    if !ROUTING_VARIANTS.contains(&variant) {
        return id.to_string();
    }
    format!("{id}:{variant}")
}

pub fn split_target(spec: &str, cfg: &BsConfig) -> ModelTarget {
    if let Some((p, m)) = spec.split_once(':') {
        if !p.is_empty() && (p == "openrouter" || cfg.providers.contains_key(p)) {
            return ModelTarget {
                provider: p.to_string(),
                model: m.to_string(),
            };
        }
    }
    ModelTarget {
        provider: cfg.provider.clone(),
        model: spec.to_string(),
    }
}

pub fn models_for(provider: &str, cfg: &BsConfig) -> Vec<ModelInfo> {
    if provider == "openrouter" {
        let mut out = curated_free();
        out.extend(curated_deepseek());
        for extra in &cfg.openrouter_models {
            if !out.iter().any(|m| m.id == *extra) {
                out.push(ModelInfo {
                    id: extra.clone(),
                    name: None,
                    context_window: 262144,
                    max_tokens: 32768,
                    vision: false,
                    paid: !extra.ends_with(":free"),
                });
            }
        }
        return out;
    }
    let Some(pc) = cfg.providers.get(provider) else {
        return Vec::new();
    };
    let mut seen = Vec::new();
    for id in &pc.models {
        if seen.contains(id) {
            continue;
        }
        seen.push(id.clone());
    }
    seen.into_iter()
        .map(|id| {
            let vision = pc.vision.as_ref().is_some_and(|v| v.contains(&id));
            let context_window = pc
                .context_windows
                .as_ref()
                .and_then(|m| m.get(&id).copied())
                .unwrap_or(262144);
            let max_tokens = pc
                .max_tokens
                .as_ref()
                .and_then(|m| m.get(&id).copied())
                .unwrap_or(32768);
            ModelInfo {
                id,
                name: None,
                context_window,
                max_tokens,
                vision,
                paid: false,
            }
        })
        .collect()
}

pub fn snapshot_reasoning(id: &str) -> Option<ReasoningFacts> {
    let cid = catalog_id(id);
    match cid {
        "poolside/laguna-s-2.1:free" | "poolside/laguna-xs-2.1:free" => Some(ReasoningFacts {
            reasoning: Some(OpenRouterReasoning { default_enabled: Some(true), ..Default::default() }),
            param: true,
        }),
        "recursive/flint-v1.0:free" => Some(ReasoningFacts {
            reasoning: Some(OpenRouterReasoning { mandatory: Some(true), ..Default::default() }),
            param: true,
        }),
        "nvidia/nemotron-3-ultra-550b-a55b:free" => Some(ReasoningFacts {
            reasoning: Some(OpenRouterReasoning {
                mandatory: Some(false),
                default_enabled: Some(true),
                supported_efforts: Some(vec!["high".into(), "medium".into(), "none".into()]),
                default_effort: Some("high".into()),
                supports_max_tokens: Some(true),
            }),
            param: true,
        }),
        "nvidia/nemotron-3.5-super-vl:free" => Some(ReasoningFacts {
            reasoning: Some(OpenRouterReasoning { mandatory: Some(false), ..Default::default() }),
            param: true,
        }),
        "google/gemma-4-31b-it:free" | "google/gemma-4-26b-a4b-it:free" => Some(ReasoningFacts {
            reasoning: Some(OpenRouterReasoning {
                mandatory: Some(false),
                default_enabled: Some(false),
                ..Default::default()
            }),
            param: true,
        }),
        "openrouter/free" | "openrouter/auto" => Some(ReasoningFacts { reasoning: None, param: true }),
        _ => None,
    }
}

pub fn reasoning_for(provider: &str, model: &str, cfg: &BsConfig) -> ReasoningSpec {
    if provider == "openrouter" {
        let cid = catalog_id(model);
        if let Some(cache) = read_model_cache() {
            if let Some(row) = cache.models.iter().find(|r| r.id == cid) {
                if let Some(rf) = &row.reasoning {
                    return spec_from_openrouter(Some(rf), ReasoningSource::OpenRouter);
                }
            }
        }
        if let Some(snap) = snapshot_reasoning(cid) {
            return spec_from_openrouter(Some(&snap), ReasoningSource::OpenRouterSnapshot);
        }
        return spec_from_openrouter(None, ReasoningSource::None);
    }
    let Some(pc) = cfg.providers.get(provider) else {
        return spec_from_declared(false, None);
    };
    if let Some(levels) = pc.reasoning_levels.as_ref().and_then(|m| m.get(model)) {
        if !levels.is_empty() {
            return spec_from_declared(true, Some(levels));
        }
    }
    let declared = pc.reasoning.as_ref().is_some_and(|v| v.iter().any(|x| x == model));
    spec_from_declared(declared, None)
}

pub fn is_vision_model(provider: &str, id: &str, cfg: &BsConfig) -> bool {
    if provider == "openrouter" {
        let cid = catalog_id(id);
        if let Some(cache) = read_model_cache() {
            if let Some(row) = cache.models.iter().find(|r| r.id == cid) {
                return row.vision;
            }
        }
        return curated_free()
            .into_iter()
            .chain(curated_deepseek())
            .any(|m| m.id == cid && m.vision);
    }
    cfg.providers
        .get(provider)
        .and_then(|p| p.vision.as_ref())
        .is_some_and(|v| v.iter().any(|x| x == id))
}

pub fn fallback_chain(cfg: &BsConfig, has_openrouter_key: bool) -> Vec<ModelTarget> {
    if let Some(fb) = &cfg.fallback_models {
        let mut out = Vec::new();
        for item in fb {
            let t = split_target(item, cfg);
            if !(t.provider == cfg.provider && t.model == cfg.model) {
                out.push(t);
            }
        }
        return out;
    }
    if cfg.provider == "openrouter" && catalog_id(&cfg.model).ends_with(":free") && has_openrouter_key {
        return DEFAULT_FREE_CHAIN
            .iter()
            .filter(|&&m| m != cfg.model)
            .map(|&m| ModelTarget {
                provider: "openrouter".into(),
                model: m.into(),
            })
            .collect();
    }
    if let Some(pc) = cfg.providers.get(&cfg.provider) {
        if let Some(fb) = &pc.fallback_models {
            return fb
                .iter()
                .map(|m| split_target(m, cfg))
                .filter(|t| !(t.provider == cfg.provider && t.model == cfg.model))
                .collect();
        }
    }
    Vec::new()
}

pub fn base_url_for(provider: &str, cfg: &BsConfig) -> Option<String> {
    if provider == "openrouter" {
        return Some(OPENROUTER_BASE.to_string());
    }
    cfg.providers.get(provider).map(|p| p.base_url.clone()).filter(|s| !s.is_empty())
}

pub fn context_window_for(provider: &str, model: &str, cfg: &BsConfig) -> usize {
    if let Some(pc) = cfg.providers.get(provider) {
        if let Some(cw) = pc.context_windows.as_ref().and_then(|m| m.get(model).copied()) {
            return cw;
        }
    }
    if provider == "openrouter" {
        let cid = catalog_id(model);
        if let Some(cache) = read_model_cache() {
            if let Some(row) = cache.models.iter().find(|r| r.id == cid) {
                if row.context > 0 {
                    return row.context;
                }
            }
        }
        for m in curated_free().into_iter().chain(curated_deepseek()) {
            if m.id == cid {
                return m.context_window;
            }
        }
    }
    262144
}

pub fn max_tokens_for(provider: &str, model: &str, cfg: &BsConfig) -> usize {
    if let Some(pc) = cfg.providers.get(provider) {
        if let Some(mt) = pc.max_tokens.as_ref().and_then(|m| m.get(model).copied()) {
            return mt;
        }
    }
    32768
}

pub async fn fetch_openrouter_models(api_key: Option<&str>) -> Result<Vec<CachedModelRow>, String> {
    let url = format!("{OPENROUTER_BASE}/models");
    let body = crate::llm::http_get_text(&url, api_key, 10_000).await?;
    let parsed: serde_json::Value = serde_json::from_str(&body).map_err(|e| e.to_string())?;
    let mut rows = Vec::new();
    let Some(arr) = parsed.get("data").and_then(|d| d.as_array()) else {
        return Err("invalid /models response".to_string());
    };
    for item in arr {
        let Some(id) = item.get("id").and_then(|s| s.as_str()) else {
            continue;
        };
        let context = item.get("context_length").and_then(|n| n.as_u64()).unwrap_or(0) as usize;
        let mods: Vec<&str> = item
            .get("architecture")
            .and_then(|a| a.get("input_modalities"))
            .and_then(|m| m.as_array())
            .map(|a| a.iter().filter_map(|x| x.as_str()).collect())
            .unwrap_or_default();
        let params: Vec<String> = item
            .get("supported_parameters")
            .and_then(|p| p.as_array())
            .map(|a| a.iter().filter_map(|x| x.as_str().map(str::to_string)).collect())
            .unwrap_or_default();
        let reasoning_obj: Option<OpenRouterReasoning> = item
            .get("reasoning")
            .and_then(|r| serde_json::from_value(r.clone()).ok());
        rows.push(CachedModelRow {
            id: id.to_string(),
            context,
            vision: mods.contains(&"image"),
            tools: params.iter().any(|p| p == "tools"),
            free: id.ends_with(":free"),
            reasoning: Some(facts_of(reasoning_obj, &params)),
        });
    }
    let _ = write_model_cache(rows.clone());
    Ok(rows)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wire_model_and_fallbacks() {
        assert_eq!(wire_model("openrouter", "deepseek/deepseek-v4-flash", "nitro"), "deepseek/deepseek-v4-flash:nitro");
        assert_eq!(wire_model("openrouter", "poolside/laguna-s-2.1:free", "nitro"), "poolside/laguna-s-2.1:free");
        assert_eq!(wire_model("local-llm", "demo-model", "nitro"), "demo-model");

        let cfg = BsConfig::default();
        let chain = fallback_chain(&cfg, true);
        assert!(!chain.is_empty());
        assert!(!chain.iter().any(|t| t.model == cfg.model));
    }

    #[test]
    fn split_target_respects_providers() {
        let mut cfg = BsConfig::default();
        cfg.providers.insert("local-llm".into(), Default::default());
        let t = split_target("local-llm:demo-model", &cfg);
        assert_eq!(t.provider, "local-llm");
        assert_eq!(t.model, "demo-model");
        let u = split_target("poolside/laguna-s-2.1:free", &cfg);
        assert_eq!(u.provider, "openrouter");
    }
}
