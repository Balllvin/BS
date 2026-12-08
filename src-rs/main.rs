fn main() {
    let rt = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()
        .expect("failed to start tokio runtime");
    let code = rt.block_on(bscode::cli::run_from_env());
    std::process::exit(code);
}
