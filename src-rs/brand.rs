pub const NAME: &str = "BS";
pub const COMMAND: &str = "bscode";
pub const VERSION: &str = env!("CARGO_PKG_VERSION");

pub const CHANGELOG_MD: &str = include_str!("../CHANGELOG.md");
pub const COMMANDS_MD: &str = include_str!("../COMMANDS.md");
pub const CREDITS_MD: &str = include_str!("../CREDITS.md");
pub const README_MD: &str = include_str!("../README.md");
pub const SECURITY_MD: &str = include_str!("../SECURITY.md");
pub const SKILL_BS_LOCAL_MD: &str = include_str!("../skills/bs-local/SKILL.md");

pub const LOGO: &[&str] = &[
    "██████╗ ███████╗",
    "██╔══██╗██╔════╝",
    "██████╔╝███████╗",
    "██╔══██╗╚════██║",
    "██████╔╝███████║",
    "╚═════╝ ╚══════╝",
];

pub const LOGO_ASCII: &[&str] = &[
    " ____   ____ ",
    "| __ ) / ___|",
    "|  _ \\ \\___ \\",
    "| |_) | ___) |",
    "|____/ |____/ ",
];

pub const SUBTITLE: &str = "Type a task, or /help for commands. Shift+Tab switches mode.";
