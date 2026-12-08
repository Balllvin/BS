use ratatui::style::{Color, Modifier, Style};

pub const BG: Color = Color::Rgb(10, 10, 10);
pub const BG_MAIN: Color = Color::Rgb(20, 20, 20);
pub const BG_HIGHLIGHT: Color = Color::Rgb(36, 36, 36);
pub const FG: Color = Color::Rgb(225, 225, 225);
pub const FG_DARK: Color = Color::Rgb(200, 200, 200);
pub const GUTTER: Color = Color::Rgb(65, 65, 65);
pub const COMMENT: Color = Color::Rgb(108, 108, 108);
pub const DARK3: Color = Color::Rgb(90, 90, 90);
pub const DARK5: Color = Color::Rgb(120, 120, 120);
pub const BLUE: Color = Color::Rgb(122, 162, 247);
pub const BLUE1: Color = Color::Rgb(58, 149, 171);
pub const CYAN: Color = Color::Rgb(125, 207, 255);
pub const GREEN: Color = Color::Rgb(158, 206, 106);
pub const MAGENTA: Color = Color::Rgb(187, 154, 247);
pub const ORANGE: Color = Color::Rgb(255, 158, 100);
pub const PURPLE: Color = Color::Rgb(157, 124, 216);
pub const RED: Color = Color::Rgb(247, 118, 142);
pub const TEAL: Color = Color::Rgb(26, 188, 156);
pub const YELLOW: Color = Color::Rgb(224, 175, 104);
pub const PLAN: Color = Color::Rgb(255, 219, 141);
pub const PROMPT_BORDER: Color = Color::Rgb(50, 50, 55);
pub const PROMPT_BORDER_ACTIVE: Color = Color::Rgb(80, 80, 88);
pub const DIFF_DEL_BG: Color = Color::Rgb(66, 14, 20);
pub const DIFF_INS_BG: Color = Color::Rgb(6, 56, 6);
pub const LINK: Color = Color::Rgb(122, 166, 218);
pub const CODE_BG: Color = Color::Rgb(28, 28, 28);

pub fn mode_color(mode_id: &str) -> Color {
    match mode_id {
        "plan" => PLAN,
        "ask" => BLUE,
        "auto" => GREEN,
        "always-approve" => RED,
        "dont-ask" => YELLOW,
        _ => FG_DARK,
    }
}

pub fn bold(c: Color) -> Style {
    Style::default().fg(c).add_modifier(Modifier::BOLD)
}

pub fn fg(c: Color) -> Style {
    Style::default().fg(c)
}

pub fn dim(c: Color) -> Style {
    Style::default().fg(c).add_modifier(Modifier::DIM)
}

pub fn italic(c: Color) -> Style {
    Style::default().fg(c).add_modifier(Modifier::ITALIC)
}
