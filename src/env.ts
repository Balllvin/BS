// Imported first by the CLI, before React and Ink load: run React's production build unless told otherwise.
// The development build checks every element and roughly halves the frame rate of the TUI.
process.env.NODE_ENV ??= 'production';
export {};
