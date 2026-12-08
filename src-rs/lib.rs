#![allow(dead_code)]

pub mod agent;
pub mod brand;
pub mod cli;
pub mod config;
pub mod guard;
pub mod kvcache;
pub mod llm;
pub mod local_opt;
pub mod mcp;
pub mod models;
pub mod peerd;
pub mod peers;
pub mod providers;
pub mod ptc;
pub mod reasoning;
pub mod sandbox;
pub mod sessions;
pub mod subagents;
pub mod tools;
pub mod tui;
pub mod update;
pub mod worktree;

#[cfg(test)]
pub(crate) static TEST_ENV_LOCK: tokio::sync::Mutex<()> = tokio::sync::Mutex::const_new(());
