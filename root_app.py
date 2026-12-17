from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pandas as pd
import streamlit as st


ROOT = Path(__file__).resolve().parent
SKIP_DIRS = {".git", ".venv", "venv", "__pycache__", "node_modules"}
RESULT_CANDIDATES = (
    ROOT / "results.csv",
    ROOT / "results" / "results.csv",
    ROOT / "output" / "results.csv",
    ROOT / "outputs" / "results.csv",
    ROOT / "build" / "results.csv",
)
SOURCE_FILES = (
    ("src/simulator.h", "Shared simulator types, constants, and interface"),
    ("src/guest_vm.c", "Guest virtual-memory behavior and page access"),
    ("src/host_vmm.c", "Host VMM policy, reclaim, sharing, and CoW"),
    ("src/main.c", "Simulation setup, workload execution, and result output"),
)
FIGURE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".webp"}

METRIC_ALIASES = {
    "Simulated Disk I/O": ("disk_io", "diskio", "swap_io", "io_count", "disk_operations"),
    "Page faults": ("page_fault", "pagefault", "faults"),
    "Double faults": ("double_fault", "doublefault"),
    "Ballooning / reclaim": ("balloon", "reclaim", "reclaimed"),
    "Sharing / CoW": ("cow", "copy_on_write", "shared", "dedup"),
}
GROUP_ALIASES = {
    "Scenario / workload": ("scenario", "workload", "trace", "benchmark"),
    "Mode": ("mode", "policy", "strategy", "configuration"),
}


def _column_for(columns: list[str], aliases: tuple[str, ...]) -> str | None:
    normalized = {
        column: re.sub(r"[^a-z0-9]+", "_", str(column).lower()).strip("_")
        for column in columns
    }
    for alias in aliases:
        for column, name in normalized.items():
            if name == alias or alias in name:
                return column
    return None


def _find_results_file() -> Path | None:
    for candidate in RESULT_CANDIDATES:
        if candidate.is_file():
            return candidate

    try:
        for candidate in ROOT.rglob("results.csv"):
            if not any(part in SKIP_DIRS for part in candidate.parts):
                return candidate
    except OSError:
        return None
    return None


@st.cache_data(show_spinner=False)
def _load_results(path_string: str, modified_time: float) -> tuple[pd.DataFrame, str | None]:
    del modified_time
    try:
        return pd.read_csv(path_string), None
    except (OSError, UnicodeError, pd.errors.ParserError, ValueError) as exc:
        return pd.DataFrame(), str(exc)


def _load_project_results() -> tuple[pd.DataFrame, Path | None, str | None]:
    path = _find_results_file()
    if path is None:
        return pd.DataFrame(), None, None
    try:
        data, error = _load_results(str(path), path.stat().st_mtime)
        return data, path, error
    except OSError as exc:
        return pd.DataFrame(), path, str(exc)


def _numeric_metric_columns(data: pd.DataFrame) -> dict[str, str]:
    found: dict[str, str] = {}
    for label, aliases in METRIC_ALIASES.items():
        column = _column_for(list(data.columns), aliases)
        if column and pd.to_numeric(data[column], errors="coerce").notna().any():
            found[label] = column

    if "Simulated Disk I/O" not in found:
        reads = _column_for(list(data.columns), ("disk_reads", "swap_reads"))
        writes = _column_for(list(data.columns), ("disk_writes", "swap_writes"))
        if reads or writes:
            found["Simulated Disk I/O"] = "__computed_disk_io__"
            data["__computed_disk_io__"] = sum(
                pd.to_numeric(data[col], errors="coerce").fillna(0)
                for col in (reads, writes)
                if col
            )
    return found


def _figures() -> list[Path]:
    directories = (ROOT / "docs" / "figures", ROOT / "figures")
    paths: list[Path] = []
    for directory in directories:
        if directory.is_dir():
            try:
                paths.extend(
                    path
                    for path in directory.rglob("*")
                    if path.is_file() and path.suffix.lower() in FIGURE_EXTENSIONS
                )
            except OSError:
                continue
    return sorted(set(paths))


def _make_targets() -> set[str]:
    makefile = ROOT / "Makefile"
    if not makefile.is_file():
        return set()
    try:
        text = makefile.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return set()
    return {
        match.group(1)
        for line in text.splitlines()
        if not line.lstrip().startswith("#")
        if (match := re.match(r"^([A-Za-z0-9_.-]+)\s*:(?![=])", line))
    }


def _source_map() -> list[tuple[str, str, list[str], bool]]:
    entries = []
    function_pattern = re.compile(
        r"(?m)^[ \t]*(?:static[ \t]+)?"
        r"(?:inline[ \t]+)?(?:[\w* \t]+?)\s+"
        r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{"
    )
    for relative_path, role in SOURCE_FILES:
        path = ROOT / relative_path
        symbols: list[str] = []
        if path.is_file() and path.suffix == ".c":
            try:
                source = path.read_text(encoding="utf-8", errors="replace")
                symbols = list(dict.fromkeys(function_pattern.findall(source)))[:12]
            except OSError:
                pass
        entries.append((relative_path, role, symbols, path.is_file()))
    return entries


def _run_simulation(target: str) -> tuple[int, str]:
    try:
        result = subprocess.run(
            ["make", target],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=180,
            check=False,
        )
        output = (result.stdout + ("\n" + result.stderr if result.stderr else "")).strip()
        return result.returncode, output or "(No command output.)"
    except subprocess.TimeoutExpired:
        return 124, "Simulation exceeded the 180-second dashboard limit."
    except OSError as exc:
        return 127, f"Could not start the simulation: {exc}"


st.set_page_config(
    page_title="VM Memory Simulator",
    page_icon="🧠",
    layout="wide",
    initial_sidebar_state="expanded",
)
st.markdown(
    """
    <style>
    .block-container {padding-top: 1.6rem; padding-bottom: 2rem; max-width: 1440px;}
    [data-testid="stMetric"] {
      border: 1px solid rgba(128,128,128,.22); border-radius: 12px;
      padding: 14px 16px; background: rgba(128,128,128,.045);
    }
    .notice {padding: 12px 16px; border-radius: 10px;
      background: rgba(56,139,253,.10); border: 1px solid rgba(56,139,253,.25);}
    </style>
    """,
    unsafe_allow_html=True,
)

st.title("Virtual-Machine Memory Management Simulator")
st.caption("CS-330 Operating Systems · interactive results and architecture dashboard")
st.markdown(
    '<div class="notice"><b>Simulation scope:</b> counters shown here are simulated '
    'swap/page-management metrics. They do not measure physical hardware activity or '
    'real disk latency.</div>',
    unsafe_allow_html=True,
)

data, result_path, load_error = _load_project_results()
if load_error:
    st.error(f"Could not read `{result_path}`: {load_error}")
elif result_path is None:
    st.info("No `results.csv` found yet. Add the simulator output or run an available target.")
else:
    st.caption(f"Results source: `{result_path.relative_to(ROOT) if result_path.is_relative_to(ROOT) else result_path}`")

targets = _make_targets()
run_targets = sorted(targets.intersection({"run", "simulate", "simulation"}))
with st.sidebar:
    st.header("Demo controls")
    if run_targets:
        selected_target = st.selectbox("Simulation target", run_targets)
        if st.button("Run / refresh simulation", type="primary", use_container_width=True):
            with st.spinner(f"Running `make {selected_target}`…"):
                return_code, output = _run_simulation(selected_target)
            with st.expander("Simulation output", expanded=return_code != 0):
                st.code(output[-12000:])
            if return_code == 0:
                st.success("Simulation command completed.")
                _load_results.clear()
                st.rerun()
            else:
                st.error(f"Simulation exited with status {return_code}.")
    elif (ROOT / "Makefile").is_file():
        st.caption("Makefile found, but no conventional `run`, `simulate`, or `simulation` target was detected.")
    else:
        st.caption("No Makefile available; simulation execution is disabled.")

    st.divider()
    st.caption("Filters update the metrics, comparison charts, and result table.")

if not data.empty:
    metric_columns = _numeric_metric_columns(data)
    scenario_column = _column_for(list(data.columns), GROUP_ALIASES["Scenario / workload"])
    mode_column = _column_for(list(data.columns), GROUP_ALIASES["Mode"])
    filtered = data.copy()

    with st.sidebar:
        for label, column in (
            ("Scenario / workload", scenario_column),
            ("Mode", mode_column),
        ):
            if column:
                choices = sorted(data[column].dropna().astype(str).unique().tolist())
                chosen = st.multiselect(label, choices, default=choices)
                filtered = filtered[filtered[column].astype(str).isin(chosen)]

    st.subheader("At a glance")
    if filtered.empty:
        st.warning("No rows match the selected filters.")
    elif metric_columns:
        cards = st.columns(min(5, len(metric_columns)))
        for index, (label, column) in enumerate(metric_columns.items()):
            value = pd.to_numeric(filtered[column], errors="coerce").mean()
            display_value = f"{value:,.2f}" if pd.notna(value) else "—"
            cards[index % len(cards)].metric(label, display_value)
        st.caption("Metric cards show the mean across the currently selected result rows.")
    else:
        st.warning("Results were loaded, but no recognized numeric simulator metrics were found.")

    overview_tab, compare_tab, figures_tab, map_tab = st.tabs(
        ["Overview", "Compare", "Project figures", "Code & architecture map"]
    )

    with overview_tab:
        st.subheader("Filtered simulation results")
        st.dataframe(filtered, use_container_width=True, hide_index=True)
        status_column = _column_for(
            list(filtered.columns), ("status", "check", "error", "valid", "passed")
        )
        if status_column and not filtered.empty:
            st.subheader("Run status")
            st.dataframe(
                filtered[[col for col in (scenario_column, mode_column, status_column) if col]],
                use_container_width=True,
                hide_index=True,
            )

    with compare_tab:
        st.subheader("Compare modes and workloads")
        group_columns = [col for col in (scenario_column, mode_column) if col]
        if metric_columns and group_columns and not filtered.empty:
            for label, metric_column in metric_columns.items():
                chart_data = filtered[group_columns + [metric_column]].copy()
                chart_data[metric_column] = pd.to_numeric(
                    chart_data[metric_column], errors="coerce"
                )
                summary = (
                    chart_data.groupby(group_columns, dropna=False)[metric_column]
                    .mean()
                    .reset_index()
                )
                st.markdown(f"**{label}**")
                if len(group_columns) == 1:
                    st.bar_chart(summary.set_index(group_columns[0]), height=260)
                else:
                    pivot = summary.pivot(
                        index=group_columns[0],
                        columns=group_columns[1],
                        values=metric_column,
                    )
                    st.bar_chart(pivot, height=300)
                st.dataframe(summary, use_container_width=True, hide_index=True)
        else:
            st.info(
                "Comparison charts need recognized numeric metrics and a scenario/workload "
                "or mode column in the CSV."
            )

    with figures_tab:
        st.subheader("Project figures")
        figure_paths = _figures()
        if not figure_paths:
            st.info("No PNG, JPEG, or WebP figures found under `docs/figures/` or `figures/`.")
        else:
            figure_names = [
                str(path.relative_to(ROOT)) if path.is_relative_to(ROOT) else path.name
                for path in figure_paths
            ]
            selected_figure = st.selectbox("Choose a figure", figure_names)
            selected_path = figure_paths[figure_names.index(selected_figure)]
            st.image(str(selected_path), caption=selected_figure, use_container_width=True)

    with map_tab:
        st.subheader("Code & architecture map")
        st.caption("Function names are read directly from the C sources when those files are present.")
        for relative_path, role, symbols, exists in _source_map():
            with st.expander(f"{'✅' if exists else '⚪'} `{relative_path}` — {role}"):
                if not exists:
                    st.caption("File not present in this checkout.")
                elif symbols:
                    st.write("**Detected functions:** " + ", ".join(f"`{name}()`" for name in symbols))
                elif relative_path.endswith(".c"):
                    st.caption("No function definitions detected by the lightweight source scan.")
                else:
                    header_path = ROOT / relative_path
                    try:
                        header_text = header_path.read_text(encoding="utf-8", errors="replace")
                        structs = re.findall(r"\b(?:struct|enum)\s+([A-Za-z_]\w*)", header_text)
                        functions = re.findall(
                            r"(?m)^[ \t]*(?:[\w* \t]+?)\s+([A-Za-z_]\w*)\s*\([^;{}]*\)\s*;",
                            header_text,
                        )
                        if structs:
                            st.write("**Types:** " + ", ".join(f"`{name}`" for name in dict.fromkeys(structs)))
                        if functions:
                            st.write("**Declared functions:** " + ", ".join(
                                f"`{name}()`" for name in dict.fromkeys(functions)
                            ))
                        if not structs and not functions:
                            st.caption("No types or function declarations detected.")
                    except OSError as exc:
                        st.error(f"Could not read header: {exc}")
        st.markdown(
            "- **Guest VM:** `src/guest_vm.c` — virtual guest page access and faults\n"
            "- **Host VMM:** `src/host_vmm.c` — host memory-management policies\n"
            "- **Ballooning, deduplication, and CoW:** inspect the VMM functions detected above\n"
            "- **Simulation entry/output:** `src/main.c`; shared declarations in `src/simulator.h`"
        )
else:
    st.subheader("Dashboard")
    st.info(
        "The dashboard is ready, but no result rows are available. Once `results.csv` is "
        "present, scenario/mode filters, metric cards, and comparisons will populate here."
    )
    tabs = st.tabs(["Project figures", "Code & architecture map"])
    with tabs[0]:
        figure_paths = _figures()
        if figure_paths:
            figure_names = [
                str(path.relative_to(ROOT)) if path.is_relative_to(ROOT) else path.name
                for path in figure_paths
            ]
            selected_figure = st.selectbox("Choose a figure", figure_names)
            st.image(
                str(figure_paths[figure_names.index(selected_figure)]),
                caption=selected_figure,
                use_container_width=True,
            )
        else:
            st.caption("No project figures found under `docs/figures/` or `figures/`.")
    with tabs[1]:
        st.caption("Source mapping works independently of whether a results CSV is present.")
        for relative_path, role, symbols, exists in _source_map():
            with st.expander(f"{'✅' if exists else '⚪'} `{relative_path}` — {role}"):
                if not exists:
                    st.caption("File not present in this checkout.")
                elif symbols:
                    st.write("**Detected functions:** " + ", ".join(f"`{name}()`" for name in symbols))
                else:
                    st.caption("Source file present; no functions detected by the lightweight scan.")
        st.markdown(
            "- **Guest VM:** `src/guest_vm.c`\n"
            "- **Host VMM / ballooning / sharing / CoW:** `src/host_vmm.c`\n"
            "- **Simulation entry and output:** `src/main.c`\n"
            "- **Shared types and interfaces:** `src/simulator.h`"
        )

if load_error:
    st.caption("Other dashboard sections remain available where local project files can be read.")