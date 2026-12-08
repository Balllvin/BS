#[derive(Clone, Debug)]
pub struct ProviderPreset {
    pub name: &'static str,
    pub base_url: &'static str,
    pub local: bool,
    pub api: &'static str,
    pub env_key: &'static str,
    pub blurb: &'static str,
}

pub const OPENROUTER_BASE: &str = "https://openrouter.ai/api/v1";

pub const PRESETS: &[ProviderPreset] = &[
    ProviderPreset {
        name: "openai",
        base_url: "https://api.openai.com/v1",
        local: false,
        api: "openai-completions",
        env_key: "OPENAI_API_KEY",
        blurb: "OpenAI platform API",
    },
    ProviderPreset {
        name: "anthropic",
        base_url: "https://api.anthropic.com",
        local: false,
        api: "anthropic-messages",
        env_key: "ANTHROPIC_API_KEY",
        blurb: "Anthropic Messages API",
    },
    ProviderPreset {
        name: "groq",
        base_url: "https://api.groq.com/openai/v1",
        local: false,
        api: "openai-completions",
        env_key: "GROQ_API_KEY",
        blurb: "Groq LPU inference",
    },
    ProviderPreset {
        name: "together",
        base_url: "https://api.together.xyz/v1",
        local: false,
        api: "openai-completions",
        env_key: "TOGETHER_API_KEY",
        blurb: "Together AI serverless",
    },
    ProviderPreset {
        name: "deepseek",
        base_url: "https://api.deepseek.com/v1",
        local: false,
        api: "openai-completions",
        env_key: "DEEPSEEK_API_KEY",
        blurb: "DeepSeek direct API",
    },
    ProviderPreset {
        name: "ollama",
        base_url: "http://127.0.0.1:11434/v1",
        local: true,
        api: "openai-completions",
        env_key: "",
        blurb: "Local Ollama server",
    },
    ProviderPreset {
        name: "lmstudio",
        base_url: "http://127.0.0.1:1234/v1",
        local: true,
        api: "openai-completions",
        env_key: "",
        blurb: "Local LM Studio server",
    },
];

pub fn preset(name: &str) -> Option<&'static ProviderPreset> {
    let q = name.trim().to_ascii_lowercase();
    PRESETS.iter().find(|p| p.name == q)
}

pub fn bs_key_env(provider: &str) -> String {
    let mut norm = String::with_capacity(provider.len());
    for c in provider.chars() {
        if c.is_ascii_alphanumeric() {
            norm.push(c.to_ascii_uppercase());
        } else {
            norm.push('_');
        }
    }
    format!("BS_{norm}_API_KEY")
}
