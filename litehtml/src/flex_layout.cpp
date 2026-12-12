#include "html.h"
#include "html_tag.h"
#include "document.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <vector>

/* Flex render statistics (EWEB_FLEX_STATS=1): per-process counts of the
 * four render call sites (column measure/place at kids[i]->render, row
 * measure it.el->render(0,0,avail), row place in render_item) plus the
 * maximum render_flex nesting depth. Nested flex compounds: an outer
 * measure pass fully lays out an inner container (measure+place), so a
 * leaf at depth d is rendered 2^d times per frame - the measurement share
 * of all flex renders is (2^d-2)/2^d in the worst case. Printed at exit. */
static uint64_t g_flex_col_m = 0, g_flex_col_p = 0;
static uint64_t g_flex_row_m = 0, g_flex_row_p = 0;
static int g_flex_depth = 0, g_flex_maxdepth = 0;
static void flex_stats_report(void)
{
	fprintf(stderr, "[flexstat] col_m=%llu col_p=%llu row_m=%llu row_p=%llu maxdepth=%d\n",
		(unsigned long long)g_flex_col_m, (unsigned long long)g_flex_col_p,
		(unsigned long long)g_flex_row_m, (unsigned long long)g_flex_row_p,
		g_flex_maxdepth);
}
static int flex_stats_enabled(void)
{
	static int s = -1;
	if (s < 0)
	{
		s = (getenv("EWEB_FLEX_STATS") != NULL) ? 1 : 0;
		if (s) atexit(flex_stats_report);
	}
	return s;
}
/* TEMPORARY diagnosis gate (EWEB_FLEXDBG=1): per-line dump of the resolved
 * flex main sizes plus the authored flex/width strings, to attribute a
 * collapsed flex item (taobao .core) to collection vs distribution. */
static int flexdbg_enabled(void)
{
	static int s = -1;
	if (s < 0) s = (getenv("EWEB_FLEXDBG") != NULL) ? 1 : 0;
	return s;
}
/* TEMPORARY diagnosis gate (EWEB_FLEXMC=1): per-child dump of the min-content
 * contributions for boxes whose class matches EWEB_FLEXMC_CLASS (default
 * "image-search-icon"), to attribute a wrong automatic minimum (taobao
 * .image-search-icon-wrapper floor 352 vs 76) to the offending child. */
static int flexmc_enabled(void)
{
	static int s = -1;
	if (s < 0) s = (getenv("EWEB_FLEXMC") != NULL) ? 1 : 0;
	return s;
}
static bool flexmc_match(const litehtml::element::ptr& el)
{
	if (!el) return false;
	const char* want = getenv("EWEB_FLEXMC_CLASS");
	if (!want || !*want) want = "image-search-icon";
	const litehtml::tchar_t* pc = el->get_attr(_t("class"), 0);
	if (!pc) return false;
	return strstr(pc, want) != NULL;
}
struct flex_depth_guard {
	flex_depth_guard() { if(++g_flex_depth > g_flex_maxdepth) g_flex_maxdepth = g_flex_depth; }
	~flex_depth_guard() { --g_flex_depth; }
};

/*
 * Flexbox (row axis) layout for litehtml.
 *
 * Implements the subset modern sites actually lean on: flex-direction row /
 * row-reverse (column degrades to block flow, which is equivalent for a
 * single column), flex-wrap, flex-basis / flex-grow / flex-shrink plus the
 * "flex" shorthand, order, justify-content, align-items and the per-item
 * align-self override. Items are laid
 * out as block-level boxes at their resolved main size, so nested flex
 * containers and ordinary block content both work unchanged.
 */

namespace litehtml
{
	struct flex_item
	{
		element::ptr	el;
		/* non-empty: anonymous flex item wrapping a contiguous text run
		 * (words + separating spaces); real CSS boxifies such runs into a
		 * single item, per-word items would overlap when the line shrinks */
		std::vector<element::ptr>	run;
		int				order;
		float			grow;
		float			shrink;
		int				base;		// outer main size before free-space distribution
		bool			has_main;	// base came from flex-basis / width
		int				ml, mr, mt, mb;
		bool			aml, amr;	// auto margins: container-resolved, see collection
		int				main;		// final outer main size
		int				cross;		// final outer cross size
		/* align-self computed value; "auto" (the initial value) computes to the
		 * container's align-items, resolved at placement. Points into the item's
		 * style storage, which outlives layout. Runs leave it null. */
		const tchar_t*	align_self;
	};
}

using namespace litehtml;

static bool flex_flag(const tchar_t* val, const tchar_t* a, const tchar_t* b = 0)
{
	if(!val) return false;
	if(!t_strcasecmp(val, a)) return true;
	if(b && !t_strcasecmp(val, b)) return true;
	return false;
}

static int flex_len(const tchar_t* v, int avail, int font_size, document* doc)
{
	if(!v || !v[0]) return 0;
	css_length l;
	l.fromString(v);
	if(l.is_predefined()) return 0;
	int px = doc->cvt_units(l, font_size, avail);
	return px > 0 ? px : 0;
}

/* Recursively flatten display:contents for the layout box tree while leaving
 * the DOM parent/child relationships untouched. */
static void collect_box_children(element::ptr parent, std::vector<element::ptr>& out)
{
	if(!parent) return;
	for(size_t i = 0; i < parent->get_children_count(); i++)
	{
		element::ptr child = parent->get_child((int)i);
		if(!child) continue;
		if(child->get_display() == display_contents)
			collect_box_children(child, out);
		else
			out.push_back(child);
	}
}

/* visibility:hidden suppresses painting and hit testing, not layout. Using
 * is_visible() here removed hidden flex/grid descendants from sizing entirely;
 * tab panels could then never be measured by ResizeObserver and activated. */
static bool participates_in_layout(const element::ptr& el)
{
	return el && el->get_display() != display_none;
}

/* gap / row-gap / column-gap: "gap: <row> [<column>]" */
static void flex_parse_gap(html_tag* el, int avail, int& row_gap, int& col_gap)
{
	row_gap = col_gap = 0;
	const tchar_t* gap_s = el->get_style_property(_t("gap"), false, 0);
	if(gap_s)
	{
		tstring gs = gap_s;
		string_vector toks;
		split_string(gs, toks, _t(" \t"));
		if(toks.size() >= 1)
			row_gap = flex_len(toks[0].c_str(), avail, el->get_font_size(), el->get_document());
		if(toks.size() >= 2)
			col_gap = flex_len(toks[1].c_str(), avail, el->get_font_size(), el->get_document());
		else
			col_gap = row_gap;
	}
	const tchar_t* cg = el->get_style_property(_t("column-gap"), false, 0);
	if(cg && !flex_flag(cg, "normal"))
		col_gap = flex_len(cg, avail, el->get_font_size(), el->get_document());
	const tchar_t* rg = el->get_style_property(_t("row-gap"), false, 0);
	if(rg && !flex_flag(rg, "normal"))
		row_gap = flex_len(rg, avail, el->get_font_size(), el->get_document());
	/* Legacy prefixed names (grid-gap: <row> [<column>]) -- still used by
	 * sites like w3.org; honoured unless the unprefixed props overrode. */
	const tchar_t* ggap = el->get_style_property(_t("grid-gap"), false, 0);
	if(ggap && !cg && !rg)
	{
		tstring gs = ggap;
		string_vector toks;
		split_string(gs, toks, _t(" \t"));
		if(toks.size() >= 1)
			row_gap = flex_len(toks[0].c_str(), avail, el->get_font_size(), el->get_document());
		if(toks.size() >= 2)
			col_gap = flex_len(toks[1].c_str(), avail, el->get_font_size(), el->get_document());
		else
			col_gap = row_gap;
	}
	const tchar_t* gcg = el->get_style_property(_t("grid-column-gap"), false, 0);
	if(gcg && !cg && !flex_flag(gcg, "normal"))
		col_gap = flex_len(gcg, avail, el->get_font_size(), el->get_document());
	const tchar_t* grg = el->get_style_property(_t("grid-row-gap"), false, 0);
	if(grg && !rg && !flex_flag(grg, "normal"))
		row_gap = flex_len(grg, avail, el->get_font_size(), el->get_document());
}

/* Preferred (max-content-ish) width of a laid-out subtree. Block-level boxes
 * report their *available* width as their own box width (block semantics), so
 * when such a box is a flex item with flex-basis:auto its base size must be
 * recovered from the children the last render() placed inside it; otherwise
 * every auto-width block item (e.g. a <li> in a nav row) measures as the whole
 * row and the shrink step slices the row into equal strips.
 * Child positions are deliberately NOT consulted: a centered line box or a
 * justify-content:center flex row stores the centering lead in left(), which
 * would inflate the preferred width by that lead. Inline siblings share one
 * line (widths add up), block-level children stack (widths compete). */
/* Max-content width of a grid container; -1 when there is no column
 * template (the generic block loop's max-of-children is correct then). */
static int grid_max_content_width(litehtml::html_tag* el, int avail);

static int preferred_content_width_impl(const litehtml::element::ptr& el);
static int preferred_content_width(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	int r = preferred_content_width_impl(el);

	/* A box's intrinsic contribution is clamped by definite min/max widths.
	 * Without this, a width:100% wrapper around a max-width:344px card reported
	 * the entire 896px gallery viewport as its flex base, so one card consumed
	 * each row instead of forming the horizontal strip. */
	auto width_limit = [&](const tchar_t* name) -> int {
		const tchar_t* raw = el->get_style_property(name, false, nullptr);
		if(!raw || !*raw) return -1;
		css_length l;
		l.fromString(raw);
		if(l.is_predefined() || l.units() == css_units_none || l.units() == css_units_percentage)
			return -1;
		int v = el->get_document()->cvt_units(l, el->get_font_size(), 0);
		if(v < 0) return -1;
		if(static_cast<html_tag*>(el)->get_box_sizing() == box_sizing_content_box)
			v += el->padding_left() + el->padding_right() + el->border_left() + el->border_right();
		return v;
	};
	int max_w = width_limit(_t("max-width"));
	if(max_w >= 0 && r > max_w) r = max_w;
	int min_w = width_limit(_t("min-width"));
	if(min_w >= 0 && r < min_w) r = min_w;

	return r;
}

/* Clamp a resolved flex base/main size (content-box px, margins excluded) by
 * the item's max-width. Per CSS Flexbox §9.7 step 5 the hypothetical main
 * size is clamped before flexing. preferred_content_width already clamps the
 * intrinsic contribution of auto-width items; an item with an explicit width
 * (or flex-basis) skipped the clamp entirely, so `width:100%; max-width:Xpx`
 * kept the full container width as its base AND handed it to render() —
 * render_box's max-width check only narrows max_width, leaving ret_width and
 * m_pos.width (the percentage base every descendant resolves against) at the
 * unclamped width, so wrapped text laid out one line wide and slid under the
 * neighbouring panel (Pinterest's "Collaborate with group boards" column).
 * Percentages resolve against the flex container content box (avail), the
 * item's containing block per spec — matching render_box's m_pct_cb_width. */
static void flex_clamp_main_by_max_width(const litehtml::element::ptr& el, int& base, int avail)
{
	if(!el) return;
	const tchar_t* raw = el->get_style_property(_t("max-width"), false, nullptr);
	if(!raw || !*raw) return;
	css_length mw;
	mw.fromString(raw);
	if(mw.is_predefined() || mw.units() == css_units_none) return;
	int v = el->get_document()->cvt_units(mw, el->get_font_size(), avail);
	/* A percentage max-width cannot be resolved without a used base: on
	 * intrinsic/measurement passes avail is 0 and the percentage would
	 * resolve to 0, clamping every hypothetical main size to zero and
	 * collapsing shrink-to-fit containers (github text-vanish). Skip the
	 * clamp there; a definite px max-width still applies. */
	if(mw.units() == css_units_percentage && avail <= 0) return;
	if(v < 0) return;
	/* `base` carries the OUTER-box (border-box) hypothetical main size for
	 * border-box items (width:100% resolves to the outer box). max-width then
	 * caps the outer box directly: converting it to a content-box cap here
	 * (v -= padding+border) mixed box spaces and clamped a 1280 outer box to
	 * 1140, so justify-content:center computed free=140 and offset the item by
	 * 70px (Pinterest footer box_k: width:100%;max-width:1440px;padding:150px
	 * landed at x=220 instead of 150, pushing document width to 1350). */
	if(v < 0) v = 0;
	if(base > v) base = v;
}
static int preferred_content_width_impl(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	litehtml::style_display d = el->get_display();
	if(el->is_replaced())
	{
		/* A replaced box with a flex display is a form widget styled as a flex
		 * container (w3.org's nav triggers are <button> styled display:flex):
		 * the widget places/paints its children itself at draw time, so they
		 * carry no laid-out width to sum (0 on the first pass, then whatever a
		 * draw-time placement left on a pseudo - a ratchet that collapsed the
		 * nav buttons to caret width), and width() is the FILL width of the
		 * last pass (the whole nav row), which inflates the owning li's flex
		 * base into a shrink/wrap ratchet. Its max-content is the widget
		 * intrinsic size, which is context-free. Any other replaced element
		 * (an <img> the page CSS scales down from a 512px source to 16px, say)
		 * must keep width(): its intrinsic size ignores the CSS scaling and
		 * would blow the row budget instead. */
		if(d == litehtml::display_flex || d == litehtml::display_inline_flex)
		{
			litehtml::size sz;
			sz.width = 0; sz.height = 0;
			el->get_content_size(sz, 0);
			return sz.width;
		}
		/* A percentage width is indefinite while the container's own size is
		 * being derived from its contents (CSS Sizing 3 §5.2.1: treat as auto),
		 * so the contribution is the intrinsic size + box. width() is the fill
		 * of the LAST pass: github's "Go to file" <input style=width:100%>
		 * reported 418px and the toolbar's max-content ballooned. Same for the
		 * very first pass (width() still 0) of an auto-width control. Media
		 * (img/video/canvas) stay on width(): their intrinsic size is the raw
		 * source and a 100% width on them means "fill", never "natural". */
		{
			litehtml::css_length cw = el->get_css_width();
			const litehtml::tchar_t* tn = el->get_tagName();
			bool media = tn && (!t_strcmp(tn, _t("img")) || !t_strcmp(tn, _t("video")) ||
								!t_strcmp(tn, _t("canvas")) || !t_strcmp(tn, _t("svg")));
			bool pct = !media && !cw.is_predefined() && cw.units() == litehtml::css_units_percentage;
			bool unset = !media && (cw.is_predefined() || cw.units() == litehtml::css_units_none) && el->width() == 0;
			if(pct || unset)
			{
				litehtml::size sz;
				sz.width = 0; sz.height = 0;
				el->get_content_size(sz, 0x3fffffff);
				if(sz.width > 0)
					return sz.width + el->padding_left() + el->padding_right() +
						   el->border_left() + el->border_right();
			}
		}
		return el->width();
	}
	if(d == litehtml::display_grid || d == litehtml::display_inline_grid)
	{
		/* A fit-content cross size (column flex align-items:center) built from
		 * the generic block loop takes the MAX child width, squeezing a
		 * multi-column grid (apple.com's .tile-ctas CTA pair) to one item
		 * wide: the track group overflows right and the pair looks
		 * off-centre. Sum the columns instead. */
		int gw = grid_max_content_width(static_cast<litehtml::html_tag*>(el), 0x3fffffff);
		if(gw >= 0) return gw;
	}
	if(d == litehtml::display_inline_text)
	{
		/* width() is whatever the LAST layout left behind - zero on the first
		 * pass - so a fit-content cross size built from it collapses the box
		 * to one word per line (apple.com's hero headline inside
		 * .tile-content{align-items:center}). Measure the run unwrapped:
		 * max-content is by definition the single-line width. */
		litehtml::size sz;
		sz.width = 0;
		sz.height = 0;
		el->get_content_size(sz, 0x3fffffff);
		return sz.width;
	}
	/* A specified definite width IS the box's max-content contribution: a leaf
	 * box sized by width (the w3.org nav chevron ::after{inline-size:.4375rem},
	 * mapped onto width) contributes that width, not the sum of its (empty)
	 * children. Under-counting it shaves a few px off the owning flex item's
	 * base size, so the shrink step slices into the item's text and the nav
	 * row wraps/overlaps where real flexbox packs it on one line. Percentages
	 * stay content-based: against an unknown shrink target they are indefinite.
	 * border-box widths already include padding and borders. */
	{
		litehtml::css_length cw = el->get_css_width();
		if(!cw.is_predefined() && cw.units() != litehtml::css_units_none &&
		   cw.units() != litehtml::css_units_percentage)
		{
			int wv = el->get_document()->cvt_units(cw, el->get_font_size(), 0);
			if(wv > 0)
			{
				if(static_cast<litehtml::html_tag*>(el)->get_box_sizing() ==
				   litehtml::box_sizing_content_box)
					wv += el->padding_left() + el->padding_right() +
						  el->border_left() + el->border_right();
				return wv;
			}
		}
	}
	if(d == litehtml::display_inline_block)
	{
		/* A definite width already returned above, so an inline-block reaching
		 * here has an indefinite (auto/percentage) width: its max-content is the
		 * shrink-to-fit preferred width derived from its CHILDREN, not the fill
		 * width() left by the previous layout pass. Returning stale width()
		 * ratcheted whenever a descendant used width:100% (Pinterest's nav
		 * `<a style=display:inline-block;width:100%>` logo link and the Log in /
		 * Sign up `<button>`s): once the box filled the row on one pass, its
		 * max-content was reported as that fill, so the flex base never shrank
		 * back and the whole nav overflowed the viewport (items pushed to
		 * x=1300..6000). Fall through to the generic child walk below. */
	}
	if(d == litehtml::display_flex || d == litehtml::display_inline_flex)
	{
		/* row flex: the items sit side by side, so their widths add up; column
		 * flex stacks them, so the widest one wins */
		const litehtml::tchar_t* dir_s = el->get_style_property(_t("flex-direction"), false, _t("row"));
		bool column = flex_flag(dir_s, "column", "column-reverse");
		int gap = 0;
		if(!column)
		{
			int rg = 0, cg = 0;
			flex_parse_gap(static_cast<litehtml::html_tag*>(el), 0, rg, cg);
			gap = cg;
		}
		int w = 0;
		int cnt = 0;
		/* Pending inter-word gap inside an anonymous text run. Layout keeps a
		 * white-space child only when it sits INSIDE a run of text items
		 * (render_flex drops it between element siblings and pops it off a
		 * run's tail), and flex_run_wrap inserts its width between the words
		 * it separates. Skipping white-space here measured every multi-word
		 * label ~2 gaps short, so a flex box's max-content under-sized the
		 * owning flex item's base and the laid-out text wrapped (w3.org's nav
		 * buttons: "Standards & groups" measured 131, laid out at 141). */
		int pend = 0;
		bool in_text_run = false;
		size_t n = el->get_children_count();
		for(size_t i = 0; i < n; i++)
		{
			litehtml::element::ptr c = el->get_child((int)i);
			if(!participates_in_layout(c)) continue;
			if(c->get_element_position() == litehtml::element_position_absolute ||
			   c->get_element_position() == litehtml::element_position_fixed) continue;
			if(c->is_white_space())
			{
				if(!column && in_text_run)
				{
					litehtml::size ssz;
					ssz.width = 0; ssz.height = 0;
					c->get_content_size(ssz, 0x3fffffff);
					pend = ssz.width;
				}
				continue;
			}
			int cw = c->margin_left() + c->margin_right() + preferred_content_width(c);
			if(column) { if(cw > w) w = cw; }
			else
			{
				if(c->get_display() == litehtml::display_inline_text)
				{
					w += pend + cw;
					pend = 0;
					in_text_run = true;
				}
				else
				{
					/* An element child closes the run: a gap pending before it
					 * is between element siblings and contributes nothing. */
					pend = 0;
					in_text_run = false;
					w += cw;
				}
				cnt++;
			}
		}
		if(!column && cnt > 1) w += gap * (cnt - 1);
		return w + el->padding_left() + el->padding_right() +
			   el->border_left() + el->border_right();
	}
	int w = 0;
	int line = 0;
	size_t n = el->get_children_count();
	for(size_t i = 0; i < n; i++)
	{
		litehtml::element::ptr c = el->get_child((int)i);
		if(!participates_in_layout(c)) continue;
		if(c->get_element_position() == litehtml::element_position_absolute ||
		   c->get_element_position() == litehtml::element_position_fixed) continue;
		int mw = c->margin_left() + c->margin_right();
		if(c->is_break())
		{
			if(line > w) w = line;
			line = 0;
			continue;
		}
		litehtml::style_display cd = c->get_display();
		if(cd == litehtml::display_inline || cd == litehtml::display_inline_text ||
		   cd == litehtml::display_inline_block || cd == litehtml::display_inline_flex ||
		   cd == litehtml::display_inline_grid || cd == litehtml::display_inline_table ||
		   c->get_float() != litehtml::float_none)
		{
			/* inline-level siblings flow into the same line; floats sit side
			 * by side at max-content too (github's floated action <li>s) */
			line += mw + preferred_content_width(c);
		}
		else
		{
			if(line > w) w = line;
			line = 0;
			int cw = mw + preferred_content_width(c);
			if(cw > w) w = cw;
		}
	}
	if(line > w) w = line;
	return w + el->padding_left() + el->padding_right() +
		   el->border_left() + el->border_right();
}

/* Height of a bare text flex item: line-height (number x font-size, or an
 * explicit length) instead of the raw font box, so a button with
 * line-height:1.5 gets the same cross size a line box would give it. */
static int flex_text_height(const litehtml::element::ptr& el, int fallback)
{
	const litehtml::tchar_t* lh = el->get_style_property(_t("line-height"), true, _t("normal"));
	if(!lh) return fallback;
	litehtml::css_length l;
	l.fromString(lh);
	if(l.is_predefined()) return fallback;
	int fs = el->get_font_size();
	if(fs <= 0 && el->parent()) fs = el->parent()->get_font_size();
	if(l.units() == litehtml::css_units_none)
		return (int)(l.val() * fs + 0.5f);
	return el->get_document()->cvt_units(l, fs, 0);
}

/* Greedy word wrap of an anonymous text run into inner px of main size.
 * With place set, every word node's m_pos is written relative to (ox, oy),
 * the flex container's content-box origin, exactly like the single-text
 * placement path. Returns the wrapped block height. */
static int flex_run_wrap(const std::vector<litehtml::element::ptr>& run, int inner,
		bool place, int ox, int oy)
{
	int lx = 0, ly = 0, lh = 0, pend = 0;
	for(size_t i = 0; i < run.size(); i++)
	{
		const litehtml::element::ptr& nd = run[i];
		if(nd->is_white_space())
		{
			if(lx > 0)
			{
				litehtml::size ssz;
				nd->get_content_size(ssz, inner);
				pend = ssz.width;
			}
			continue;
		}
		litehtml::size sz;
		nd->get_content_size(sz, inner);
		int nlh = flex_text_height(nd, sz.height);
		if(lx > 0 && lx + pend + sz.width > inner)
		{
			ly += lh;
			lx = 0;
			pend = 0;
			lh = 0;
		}
		int nx = (lx > 0) ? lx + pend : 0;
		if(place)
		{
			litehtml::position& np = nd->get_position();
			np.x		= ox + nx;
			np.y		= oy + ly;
			np.width	= sz.width;
			np.height	= nlh;
		}
		lx = nx + sz.width;
		pend = 0;
		if(nlh > lh) lh = nlh;
	}
	return ly + lh;
}

/* Explicit min-width of a box as an OUTER (border-box) width, or -1 when it
 * is auto / a percentage / a keyword that leaves the automatic minimum in
 * force. `max-content` resolves to the preferred width, which is how
 * github's Primer buttons (min-width:max-content) refuse to shrink into
 * their label; an explicit 0 means "no floor" and is returned as 0. */
static int flex_explicit_min_width(const litehtml::element::ptr& el)
{
	if(!el) return -1;
	const litehtml::tchar_t* mw = el->get_style_property(_t("min-width"), false, nullptr);
	if(!mw || !*mw) return -1;
	if(!t_strcmp(mw, _t("max-content"))) return preferred_content_width(el);
	litehtml::css_length l;
	l.fromString(mw);
	if(l.is_predefined() || l.units() == litehtml::css_units_none ||
	   l.units() == litehtml::css_units_percentage)
	{
		/* a bare "0" parses as css_units_none */
		if(!l.is_predefined() && l.units() == litehtml::css_units_none && l.val() == 0) return 0;
		return -1;
	}
	int v = el->get_document()->cvt_units(l, el->get_font_size(), 0);
	if(v < 0) return -1;
	if(v > 0 && static_cast<litehtml::html_tag*>(el)->get_box_sizing() == litehtml::box_sizing_content_box)
		v += el->padding_left() + el->padding_right() + el->border_left() + el->border_right();
	return v;
}

/* Automatic minimum size of a flex item (min-content): shrinking below the
 * widest unsplittable word makes glyphs overflow into the neighbour item,
 * which is exactly the nav-row overlap real flexbox never shows. */
static int flex_min_content_inner_impl(const litehtml::element::ptr& el);
static int flex_min_content_inner(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	/* A specified min-width (INCLUDING 0) replaces the automatic content-based
	 * minimum size (CSS Flexbox 4.5: the automatic minimum applies only when
	 * min-width is auto). github's Primer flex children carry min-width:0, so a
	 * wide nowrap <pre>/table inside the README (max-content ~15000px, though its
	 * laid-out width is capped to the column) must NOT become the shrink floor
	 * and blow the readme column past the container (Box_2 measured 15486px in a
	 * 904px row, pushing the article to x=7270, off-screen -> blank body). */
	int emw = flex_explicit_min_width(el);
	if(emw >= 0)
	{
		/* flex_explicit_min_width returns the outer (border-box) value; strip
		 * padding/border to get the inner shrink floor. */
		int inner = emw - el->padding_left() - el->padding_right() -
					el->border_left() - el->border_right();
		return inner > 0 ? inner : 0;
	}
	return flex_min_content_inner_impl(el);
}
static int flex_min_content_inner_impl(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	/* A specified definite width IS the box's min-content size. Falling back
	 * to children / replaced intrinsics instead clamped w3.org's .logo-link
	 * shrink to the SVG logo's 480px default width (its span carries
	 * width:clamp(...)), inflating the logo item fourfold and pushing the
	 * whole nav row off screen. Percentages stay content-based: against an
	 * unknown shrink target they are indefinite. */
	litehtml::css_length cw = el->get_css_width();
	if(!cw.is_predefined() && cw.units() != litehtml::css_units_none &&
	   cw.units() != litehtml::css_units_percentage)
	{
		int wv = el->get_document()->cvt_units(cw, el->get_font_size(), 0);
		if(wv > 0)
		{
			/* callers add padding/border back; a border-box width has them inside */
			if(static_cast<litehtml::html_tag*>(el)->get_box_sizing() == litehtml::box_sizing_border_box)
			{
				wv -= el->padding_left() + el->padding_right() + el->border_left() + el->border_right();
				if(wv < 0) wv = 0;
			}
			return wv;
		}
	}
	litehtml::style_display d = el->get_display();
	bool flexd = (d == litehtml::display_flex || d == litehtml::display_inline_flex);
	if(el->is_replaced() && !flexd)
	{
		/* Intrinsic, not the last laid-out width: reading m_pos here fed the
		 * previous pass' resolved size back into the shrink clamp and ratcheted
		 * the item wider on every relayout. But the raw source intrinsic is
		 * wrong too when the page scales the box through the other axis
		 * (.icon{height:16px} on a 512x512 source): the shrink floor then blew
		 * the item past the row budget and pushed the trailing nav items off
		 * screen. Resolve a definite CSS height through the aspect ratio, the
		 * way el_image::render does; a definite CSS width is handled above. */
		litehtml::size sz;
		sz.width = 0; sz.height = 0;
		el->get_content_size(sz, 0);
		litehtml::css_length ch = el->get_css_height();
		int res = sz.width;
		if(!ch.is_predefined() && ch.units() != litehtml::css_units_percentage &&
		   sz.width > 0 && sz.height > 0)
		{
			int hv = el->get_document()->cvt_units(ch, el->get_font_size(), 0);
			if(hv > 0)
				res = (int)((float)hv * (float)sz.width / (float)sz.height);
		}
		/* Honour max-width: a replaced element capped by max-width (github's
		 * .markdown-body img{max-width:100%}, a wide README banner/SVG with no
		 * width attribute) scales with its containing block, so its intrinsic
		 * size must NOT become the flex item's automatic minimum and blow the
		 * row past the container (the readme column measured ~15000-19000px wide
		 * and overflowed/clipped to blank). A percentage max-width is scalable to
		 * the container, so it contributes nothing to the shrink floor; a
		 * definite max-width clamps the intrinsic. */
		const litehtml::tchar_t* mxw = el->get_style_property(_t("max-width"), false, nullptr);
		if(mxw && *mxw && t_strcmp(mxw, _t("none")))
		{
			litehtml::css_length ml;
			ml.fromString(mxw);
			if(!ml.is_predefined())
			{
				if(ml.units() == litehtml::css_units_percentage)
					res = 0;
				else if(ml.units() != litehtml::css_units_none)
				{
					int mv = el->get_document()->cvt_units(ml, el->get_font_size(), 0);
					if(mv >= 0 && res > mv) res = mv;
				}
			}
		}
		return res;
	}
	if(d == litehtml::display_inline_text)
	{
		/* min-content of a text run is its LONGEST WORD. Reading the laid-out
		 * run width made every shrink floor equal the current base, so an
		 * over-budget row could never shrink and overflowed the container
		 * instead (narrow windows pushed the trailing nav items off screen).
		 * With white-space:nowrap the run cannot split at all, so its
		 * min-content IS the full text width (apple.com's CTA pills). */
		litehtml::tstring t;
		el->get_text(t);
		litehtml::uint_ptr f = el->get_font();
		litehtml::document* doc = el->get_document();
		if(!f || !doc || !doc->container()) return el->width();
		litehtml::white_space ws = el->get_white_space();
		if(ws == litehtml::white_space_nowrap || ws == litehtml::white_space_pre)
		{
			return doc->container()->text_width(t.c_str(), f);
		}
		int w = 0;
		std::string cur;
		for(const char* p = t.c_str(); ; p++)
		{
			if(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == 0)
			{
				if(!cur.empty())
				{
					int cw = doc->container()->text_width(cur.c_str(), f);
					if(cw > w) w = cw;
					cur.clear();
				}
				if(*p == 0) break;
			}
			else cur += *p;
		}
		return w;
	}
	if(d == litehtml::display_inline_block)
	{
		return el->width();
	}
	int w = 0;
	size_t n = el->get_children_count();
	/* Under white-space:nowrap the whole inline run stays on ONE line, so the
	 * floor is the SUM of the inline children, not the widest of them. Splitting
	 * "Learn more" into text nodes and taking the max measured only the longest
	 * fragment, which shrank apple.com's min-content CTA tracks below the label
	 * and let the text spill out of the pill. */
	litehtml::white_space ws = el->get_white_space();
	bool one_line = flexd || ws == litehtml::white_space_nowrap || ws == litehtml::white_space_pre;
	for(size_t i = 0; i < n; i++)
	{
		litehtml::element::ptr c = el->get_child((int)i);
		if(!participates_in_layout(c)) continue;
		if(c->get_element_position() == litehtml::element_position_absolute ||
		   c->get_element_position() == litehtml::element_position_fixed) continue;
		/* A flex container boxifies only its non-whitespace children into items
		 * (render_flex and preferred_content_width both drop is_white_space()),
		 * so the automatic minimum must not sum the inter-item whitespace runs
		 * either: taobao's .image-search-icon-wrapper (pic + 搜同款, base 76)
		 * carried six whitespace text nodes totalling ~138px plus ~142px more
		 * inside .image-search-icon-pic, so the shrink floor came out 352 and
		 * the §9.7 clamp RAISED the item's main size to 352 inside a 100px
		 * fit-content pill - justify-content:center then centred the camera and
		 * label ~160px right of the pill, over the promo cluster. */
		if(flexd && c->is_white_space()) continue;
		/* a child's contribution is its OUTER width: inner floor plus its own
		 * padding and borders. Summing bare inner widths dropped 16px of button
		 * padding per github nav item (583 vs 693), so the nav shrank below
		 * its nowrap labels and "Open Source" broke across two lines. */
		int cw = flex_min_content_inner(c) + c->padding_left() + c->padding_right() +
				 c->border_left() + c->border_right();
		if(flexmc_enabled() && flexmc_match(el))
		{
			const litehtml::tchar_t* pc = el->get_attr(_t("class"), 0);
			fprintf(stderr, "[flexmc] el=%s child#%zu tag=%s ccls=%s disp=%d ws=%d cw=%d childw=%d\n",
					pc ? pc : "", i, c->get_tagName(),
					(c && c->get_attr(_t("class"), 0)) ? c->get_attr(_t("class"), 0) : "",
					(int)c->get_display(), (int)c->is_white_space(), cw, c->width());
		}
		if(one_line)
		{
			/* row flex: the items sit side by side even at min-content, so
			 * their floors add up (a replaced flex box - w3.org's nav button
			 * widget - reaches here: its label can clip, so its floor is the
			 * longest label word plus the caret, not the full label) */
			int ml = c->margin_left(), mr = c->margin_right();
			/* An automatic margin (w3.org account li margin-inline-start:auto)
			 * still holds the free space it absorbed on the last pack; feeding
			 * that back inflated the nav ul's min-content floor above the row
			 * budget so the row could never shrink and the account item landed
			 * past the right edge. Auto margins contribute 0 to intrinsics. */
			const litehtml::tchar_t* tn = c->get_tagName();
			if(tn && tn[0])
			{
				litehtml::html_tag* ct = static_cast<litehtml::html_tag*>(c);
				if(ct->margin_left_is_auto()) ml = 0;
				if(ct->margin_right_is_auto()) mr = 0;
			}
			w += ml + mr + cw;
		}
		else if(cw > w)
		{
			w = cw;
		}
	}
	return w;
}

/* True when the element itself, or any in-flow descendant reachable without
 * crossing an absolutely positioned / flex / grid formatting boundary, carries
 * a percentage width. A column flex container with a definite cross size and
 * align-items other than stretch sizes such an item to the container width:
 * per CSS Sizing 3 §5.2.1 the percentage IS definite for layout once the
 * container's cross size is definite, so the item's used width is the full
 * line, not its intrinsic max-content (workspace.google.com's migration
 * picture: .Template6040_featureImage{display:flex;flex-direction:column;
 * align-items:center;width:100%} > picture{width:auto} > img{width:100%} -
 * measuring the item by its intrinsic content left the 802px column with a
 * 42px icon, because the img's 100% resolved against that same measurement).
 * Flex/grid subtrees are skipped: their items are sized by their own layout
 * algorithm, a percentage width inside does not make the outer box fill. */
static bool flex_subtree_has_percent_width(const litehtml::element::ptr& el, int depth)
{
	if(!el || depth > 12) return false;
	litehtml::css_length cw = el->get_css_width();
	if(!cw.is_predefined() && cw.units() == litehtml::css_units_percentage) return true;
	litehtml::style_display d = el->get_display();
	if(d == litehtml::display_inline_text) return false;
	if(d == litehtml::display_flex || d == litehtml::display_inline_flex ||
	   d == litehtml::display_grid || d == litehtml::display_inline_grid) return false;
	for(size_t i = 0; i < el->get_children_count(); i++)
	{
		litehtml::element::ptr c = el->get_child((int)i);
		if(!participates_in_layout(c)) continue;
		if(c->get_element_position() == litehtml::element_position_absolute ||
		   c->get_element_position() == litehtml::element_position_fixed) continue;
		if(flex_subtree_has_percent_width(c, depth + 1)) return true;
	}
	return false;
}

static int flex_min_content(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	return flex_min_content_inner(el) + el->padding_left() + el->padding_right() +
		   el->border_left() + el->border_right();
}

/* Min-content CONTRIBUTION of a grid item (css-sizing-3 5.2): the outer
 * min-content size with a specified min-width acting as a FLOOR only - unlike
 * the flexbox automatic minimum size, where a specified min-width REPLACES the
 * content floor (flex_min_content_inner). Reusing the flex rule for track
 * sizing collapsed apple.com's .button{min-width:26px;white-space:nowrap} in a
 * 'grid-template-columns:min-content' track to the 26px floor and let the
 * nowrap label spill out of the pill onto its neighbour. */
static int grid_min_content_contrib(const litehtml::element::ptr& el)
{
	if(!el) return 0;
	int inner = flex_min_content_inner_impl(el);
	int emw = flex_explicit_min_width(el);
	if(emw >= 0)
	{
		int emw_inner = emw - el->padding_left() - el->padding_right() -
						el->border_left() - el->border_right();
		if(emw_inner > inner) inner = emw_inner;
	}
	return inner + el->padding_left() + el->padding_right() +
		   el->border_left() + el->border_right();
}

int litehtml::html_tag::render_flex( int x, int y, int max_width, bool second_pass /*= false*/ )
{
	flex_depth_guard _fdg;
	int parent_width = max_width;

	calc_outlines(parent_width);

	m_pos.clear();
	m_pos.move_to(x, y);
	m_pos.x += content_margins_left();
	m_pos.y += content_margins_top();

	int ret_width = 0;
	int avail = max_width;
	bool width_auto = true;

	if(m_pct_cb_width > 0)
	{
		/* A row flex item's used main size is the FLEXED value render() passed
		 * as parent_width and it OVERRIDES the item's own specified width
		 * (Flexbox §9.7: the used main size is the flexed size). Without this a
		 * flex item that is itself a flex container kept honouring its declared
		 * width: taobao's .core J_Core - which 603.js pins to inline width:0
		 * after reading a negative offsetWidth - stayed avail=0 and collapsed
		 * its already-populated carousel to a blank column even though the
		 * outer flex algorithm had allotted it main=672. m_pct_cb_width>0 marks
		 * the row PLACE pass (render_item); the MEASURE pass renders items
		 * directly with m_pct_cb_width==0 so base sizes keep the specified
		 * width. Self flex-direction is irrelevant: a row parent's main axis is
		 * horizontal, so the item's used WIDTH is the flexed main size. */
		int flexed = parent_width - (margin_left() + margin_right())
			- (m_padding.left + m_borders.left + m_padding.right + m_borders.right);
		if(flexed < 0) flexed = 0;
		ret_width = avail = flexed;
		width_auto = false;
	}
	else if(!m_css_width.is_predefined())
	{
		/* Resolve a percentage width against the containing block's used
		 * content width (parent_width), not calc_width's recursive walk of
		 * ancestors' specified widths — that walk ignores an ancestor's
		 * max-width clamp and over-measures every percentage descendant
		 * (see the matching fix in html_tag::render_box). */
		int w = (m_css_width.units() == css_units_percentage && !is_body() && have_parent() && parent_width > 0)
			? get_document()->cvt_units(m_css_width, m_font_size, parent_width)
			: calc_width(parent_width);
		if(m_box_sizing == box_sizing_border_box)
		{
			w -= m_padding.width() + m_borders.width();
		}
		ret_width = avail = w;
		width_auto = false;
	}
	else if(avail)
	{
		avail -= content_margins_left() + content_margins_right();
	}

	if(!m_css_max_width.is_predefined() && !second_pass)
	{
		int mw = get_document()->cvt_units(m_css_max_width, m_font_size, parent_width);
		if(m_box_sizing == box_sizing_border_box)
		{
			mw -= m_padding.left + m_borders.left + m_padding.right + m_borders.right;
		}
		if(avail > mw)
		{
			avail = mw;
		}
	}
	if(avail < 0) avail = 0;

	const tchar_t* dir_s = get_style_property(_t("flex-direction"), false, _t("row"));
	if(flex_flag(dir_s, "column", "column-reverse"))
	{
		/* Real column flex. Degrading to block flow lost BOTH axes' alignment:
		 * apple.com centres each tile's copy with align-items:center and pins
		 * the AirPods tile copy to the bottom with justify-content:flex-end,
		 * neither of which block flow can express (the copy rendered full-width
		 * at the top, so callouts sat left and overlaid art). Main axis is
		 * vertical here, cross axis horizontal. */
		bool col_reverse = flex_flag(dir_s, "column-reverse");
		const tchar_t* col_jc = get_style_property(_t("justify-content"), false, _t("flex-start"));
		const tchar_t* col_ai = get_style_property(_t("align-items"), false, _t("stretch"));

		std::vector<element::ptr> kids;
		std::vector<element::ptr> layout_children;
		std::vector<int> ord;
		collect_box_children(this, layout_children);
		for(auto& el : layout_children)
		{
			if(!participates_in_layout(el)) continue;
			element_position ep = el->get_element_position();
			if(ep == element_position_absolute || ep == element_position_fixed) continue;
			if(el->is_white_space()) continue;
			const tchar_t* o = el->get_style_property(_t("order"), false, _t("0"));
			ord.push_back(o ? atoi(o) : 0);
			kids.push_back(el);
		}
		{
			std::vector<size_t> idx(kids.size());
			for(size_t i = 0; i < idx.size(); i++) idx[i] = i;
			std::stable_sort(idx.begin(), idx.end(),
					[&ord](size_t a, size_t b){ return ord[a] < ord[b]; });
			std::vector<element::ptr> sorted;
			sorted.reserve(idx.size());
			for(size_t i = 0; i < idx.size(); i++) sorted.push_back(kids[idx[i]]);
			kids.swap(sorted);
			if(col_reverse) std::reverse(kids.begin(), kids.end());
		}

		int row_gap = 0, col_gap = 0;
		flex_parse_gap(this, avail, row_gap, col_gap);
		bool ai_stretch = flex_flag(col_ai, "stretch", "normal");

		int n = (int)kids.size();
		std::vector<int> cw(n, 0), chh(n, 0), mtv(n, 0), mbv(n, 0), wv(n, -1);
		std::vector<bool> aml(n, false), amr(n, false);
		int total = 0;
		for(int i = 0; i < n; i++)
		{
			mtv[i] = kids[i]->margin_top();
			mbv[i] = kids[i]->margin_bottom();
			if(kids[i]->is_html_tag())
			{
				html_tag* kt = static_cast<html_tag*>(kids[i]);
				aml[i] = kt->m_css_margins.left.is_predefined();
				amr[i] = kt->m_css_margins.right.is_predefined();
			}
			int w;
			if(ai_stretch)
			{
				w = avail;
			}
			else
			{
				/* cross size is fit-content: max-content capped by the line.
				 * +1px slack: preferred widths truncate float text advances, and
				 * a box one pixel short of the one-line width wraps the headline
				 * (apple.com's "iPhone 18 Pro" hero). */
				w = preferred_content_width(kids[i]) + 1;
				if(w > avail) w = avail;
				if(w < 0) w = 0;
				/* A percentage width inside the item is definite against this
				 * container's definite cross size, so the item fills the line
				 * instead of collapsing onto its intrinsic content. Measuring it
				 * at `avail` also gives the inner percentages a definite basis on
				 * the measurement pass (see flex_subtree_has_percent_width). */
				if(!width_auto && w < avail && flex_subtree_has_percent_width(kids[i], 0))
				{
					w = avail;
				}
			}
			if (flex_stats_enabled()) g_flex_col_m++;
			wv[i] = w;
			kids[i]->render(0, 0, w, second_pass);
			/* Main size is the child's OUTER height: boxes whose space comes from
			 * padding alone (the .l-frame aspect-ratio trick: content height 0 +
			 * padding-bottom, w3.org's card images) otherwise contribute nothing
			 * and the column collapses over them. */
			chh[i] = kids[i]->get_position().height + mtv[i] + mbv[i]
				+ kids[i]->padding_top() + kids[i]->padding_bottom()
				+ kids[i]->border_top() + kids[i]->border_bottom();
			/* Cross size is the child's ACTUAL outer width, not the width we
			 * offered: a child with a declared width of its own but no in-flow
			 * content (apple.com's gallery strip, .media-gallery-item-container
			 * with width:calc(var+var) and every tile position:absolute) probes
			 * preferred_content_width()==0, so the probe was 1px and
			 * align-items:center then "centred" a 701px strip at (avail-1)/2 -
			 * the left edge landed on the viewport middle. */
			cw[i] = kids[i]->get_position().width
				+ kids[i]->padding_left() + kids[i]->padding_right()
				+ kids[i]->border_left() + kids[i]->border_right()
				+ kids[i]->margin_left() + kids[i]->margin_right();
			if(cw[i] > avail) cw[i] = avail;
			if(getenv("EWEB_COLDBG"))
				fprintf(stderr, "[coldbg] cont=%s kid=%s cw=%d chh=%d ml=%d mr=%d posw=%d posx=%d\n",
					get_attr(_t("class"), 0) ? get_attr(_t("class"), 0) : "-",
					kids[i]->get_attr(_t("class"), 0) ? kids[i]->get_attr(_t("class"), 0) : kids[i]->get_tagName(),
					cw[i], chh[i], kids[i]->margin_left(), kids[i]->margin_right(),
					kids[i]->get_position().width, kids[i]->get_position().x);
			total += chh[i];
			if(i + 1 < n) total += row_gap;
		}

		int fixed_h = 0;
		bool has_fixed_h = !m_css_height.is_predefined() && m_css_height.units() != css_units_none;
		if(has_fixed_h)
		{
			if(m_css_height.units() == css_units_percentage)
			{
				/* A percentage block size resolves against a definite ancestor
				 * height only. An auto-height parent makes it compute to auto,
				 * so the column must be content-driven: w3.org's
				 * .card{block-size:100%;flex-direction:column} sits in a
				 * content-sized li, and resolving 100% against the parent's
				 * still-zero m_pos.height collapsed every card to height 0,
				 * dropping the whole ecosystems grid. Mirrors the row-flex
				 * cross-size handling below (get_predefined_height walks the
				 * percentage chain and returns false when no ancestor supplies
				 * a definite height). */
				int spec_h = 0;
				if(get_predefined_height(spec_h))
					fixed_h = spec_h;
				else
					has_fixed_h = false;
			}
			else
			{
				fixed_h = get_document()->cvt_units(m_css_height, m_font_size, 0);
			}
			if(has_fixed_h && m_box_sizing == box_sizing_border_box)
				fixed_h -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
			if(fixed_h < 0) fixed_h = 0;
		}
		/* A definite block size is the flex container's used height, not a
		 * lower bound for its contents. Overflowing items remain overflowing;
		 * growing the box to total made taobao's 29px placeholder viewport as
		 * tall as all three 50px rotating rows and leaked every word. */
		int cont_h = has_fixed_h ? fixed_h : total;
		/* Cap before the min floor: on a min>max conflict the min wins. */
		{
			int mxh = content_box_max_height();
			if(mxh >= 0 && cont_h > mxh) cont_h = mxh;
		}
		if(!m_css_min_height.is_predefined() && m_css_min_height.units() != css_units_none)
		{
			int mh = get_document()->cvt_units(m_css_min_height, m_font_size, 0);
			if(m_box_sizing == box_sizing_border_box)
				mh -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
			if(mh > cont_h) cont_h = mh;
		}

		/* Main-axis flexing (css-flexbox §9.7): grow/shrink the items' outer
		 * heights into the container's block size. Without it a height:100%
		 * column (EwokOS term.html: body > .desktop > .window > .winbody, all
		 * flex:1) packs every item at content height and the window never
		 * fills the viewport. */
		std::vector<int> mbase(n, 0), mforce(n, -1);
		std::vector<float> mgrow(n, 0.0f), mshrink(n, 1.0f);
		{
			int sum_base = 0;
			for(int i = 0; i < n; i++)
			{
				mbase[i] = chh[i];
				if(!kids[i]->is_html_tag()) { sum_base += mbase[i]; continue; }
				const tchar_t* sh = kids[i]->get_style_property(_t("flex"), false, 0);
				bool basis_set = false, basis_auto = true;
				if(sh && *sh)
				{
					tstring ssh = sh;
					std::vector<tstring> tok;
					for(size_t p = 0; p < ssh.length();)
					{
						while(p < ssh.length() && (ssh[p] == _t(' ') || ssh[p] == _t('\t'))) p++;
						size_t q = p;
						while(q < ssh.length() && ssh[q] != _t(' ') && ssh[q] != _t('\t')) q++;
						if(q > p) tok.push_back(ssh.substr(p, q - p));
						p = q;
					}
					if(!tok.empty() && !t_strcasecmp(tok[0].c_str(), _t("none")))
					{
						mgrow[i] = 0; mshrink[i] = 0;
					}
					else if(!tok.empty() && !t_strcasecmp(tok[0].c_str(), _t("auto")))
					{
						mgrow[i] = 1; mshrink[i] = 1;
					}
					else
					{
						if(tok.size() >= 1) mgrow[i] = (float)atof(tok[0].c_str());
						if(tok.size() >= 2) mshrink[i] = (float)atof(tok[1].c_str());
						basis_auto = (tok.size() >= 3);
						if(tok.size() >= 3)
						{
							css_length bl;
							bl.fromString(tok[2].c_str());
							if(!bl.is_predefined())
							{
								mbase[i] = (bl.units() == css_units_percentage
									? bl.calc_percent(cont_h)
									: get_document()->cvt_units(bl, kids[i]->get_font_size(), 0))
									+ mtv[i] + mbv[i];
								basis_set = true;
								basis_auto = false;
							}
						}
						if(!basis_set && !basis_auto)
						{
							/* flex:1 == 1 1 0%: omitted basis is zero, not auto */
							mbase[i] = mtv[i] + mbv[i];
							basis_set = true;
						}
					}
				}
				const tchar_t* v = kids[i]->get_style_property(_t("flex-grow"), false, 0);
				if(v) mgrow[i] = (float)atof(v);
				v = kids[i]->get_style_property(_t("flex-shrink"), false, 0);
				if(v) mshrink[i] = (float)atof(v);
				v = kids[i]->get_style_property(_t("flex-basis"), false, 0);
				if(v && !flex_flag(v, "auto", "content"))
				{
					css_length bl;
					bl.fromString(v);
					if(!bl.is_predefined())
					{
						mbase[i] = (bl.units() == css_units_percentage
							? bl.calc_percent(cont_h)
							: get_document()->cvt_units(bl, kids[i]->get_font_size(), 0))
							+ mtv[i] + mbv[i];
					}
				}
				sum_base += mbase[i];
			}
			int gaps = (n > 0 ? (n - 1) * row_gap : 0);
			int free = cont_h - sum_base - gaps;
			auto outer_max = [&](int i) -> int {
				html_tag* kt = static_cast<html_tag*>(kids[i]);
				int mx = kt->content_box_max_height();
				if(mx < 0) return -1;
				int padb = kt->padding_top() + kt->padding_bottom() + kt->border_top() + kt->border_bottom();
				return mx + mtv[i] + mbv[i] + (kt->get_box_sizing() == box_sizing_border_box ? 0 : padb);
			};
			auto outer_min = [&](int i) -> int {
				html_tag* kt = static_cast<html_tag*>(kids[i]);
				int padb = kt->padding_top() + kt->padding_bottom() + kt->border_top() + kt->border_bottom();
				bool bb = kt->get_box_sizing() == box_sizing_border_box;
				if(!kt->m_css_min_height.is_predefined() && kt->m_css_min_height.units() != css_units_none)
				{
					int mn = kt->m_css_min_height.units() == css_units_percentage
						? kt->m_css_min_height.calc_percent(cont_h)
						: get_document()->cvt_units(kt->m_css_min_height, kt->get_font_size(), 0);
					if(mn < 0) mn = 0;
					return mn + mtv[i] + mbv[i] + (bb ? 0 : padb);
				}
				/* §4.5 automatic minimum: content floor unless the item scrolls */
				if(kt->get_overflow() != overflow_visible) return mtv[i] + mbv[i];
				return chh[i];
			};
			std::vector<bool> frozen(n, false);
			for(int pass = 0; pass < n + 1 && free != 0; pass++)
			{
				float tw = 0;
				for(int i = 0; i < n; i++)
					if(!frozen[i]) tw += (free > 0 ? mgrow[i] : mshrink[i] * (float)mbase[i]);
				if(tw <= 0) break;
				bool clamped = false;
				int spent = 0;
				for(int i = 0; i < n; i++)
				{
					if(frozen[i]) continue;
					float w = (free > 0 ? mgrow[i] : mshrink[i] * (float)mbase[i]);
					if(w <= 0) { frozen[i] = true; continue; }
					int nh = mbase[i] + (int)((float)free * w / tw);
					if(free > 0)
					{
						int mx = outer_max(i);
						if(mx >= 0 && nh > mx) { nh = mx; frozen[i] = true; clamped = true; }
					}
					else
					{
						int mn = outer_min(i);
						if(nh < mn) { nh = mn; frozen[i] = true; clamped = true; }
					}
					spent += nh - mbase[i];
					mbase[i] = nh;
				}
				free -= spent;
				if(!clamped) break;
			}
			for(int i = 0; i < n; i++)
			{
				if(mbase[i] == chh[i] || !kids[i]->is_html_tag()) continue;
				html_tag* kt = static_cast<html_tag*>(kids[i]);
				int fh = mbase[i] - mtv[i] - mbv[i];
				if(kt->get_box_sizing() != box_sizing_border_box)
					fh -= kt->padding_top() + kt->padding_bottom() + kt->border_top() + kt->border_bottom();
				if(fh < 0) fh = 0;
				mforce[i] = fh;
			}
			/* flexed heights are the packed main sizes now */
			total = gaps;
			for(int i = 0; i < n; i++) total += mbase[i];
		}

		/* main-axis (vertical) packing of leftover space */
		int lead = 0, jgap = 0;
		int free = cont_h - total;
		if(free > 0)
		{
			if(flex_flag(col_jc, "center")) lead = free / 2;
			else if(flex_flag(col_jc, "flex-end", "end")) lead = free;
			else if(flex_flag(col_jc, "space-between") && n > 1) jgap = free / (n - 1);
			else if(flex_flag(col_jc, "space-around") && n > 0) { jgap = free / n; lead = jgap / 2; }
			else if(flex_flag(col_jc, "space-evenly") && n > 0) { jgap = free / (n + 1); lead = jgap; }
		}

		int yy = lead;
		for(int i = 0; i < n; i++)
		{
			int ix = 0;
			/* align-self overrides the container's align-items on the cross
			 * (horizontal) axis; "auto" falls back to col_ai. cw[i] was measured
			 * under the container-wide stretch flag, so a non-stretch override
			 * can only reposition within avail, never re-fit the item. */
			const tchar_t* as = kids[i]->get_style_property(_t("align-self"), false, _t("auto"));
			const tchar_t* eff_ai = (as && !flex_flag(as, "auto")) ? as : col_ai;
			if(aml[i] || amr[i])
			{
				/* css-flexbox §8.1: auto margins on the cross axis absorb the
				 * leftover space before align-items (margin:0 auto centres a
				 * max-width-clamped column item, EwokOS term.html .desktop).
				 * Placement offset only: feeding used margins back into the
				 * measurement pass would ratchet the centering on relayout. */
				int freec = avail - cw[i];
				if(freec < 0) freec = 0;
				if(aml[i] && amr[i]) ix = freec / 2;
				else if(aml[i]) ix = freec;
			}
			else if(!flex_flag(eff_ai, "stretch", "normal"))
			{
				if(flex_flag(eff_ai, "center")) ix = (avail - cw[i]) / 2;
				else if(flex_flag(eff_ai, "flex-end", "end")) ix = avail - cw[i];
			}
			/* Same shift trick as the row path: when the item's measured
			 * outer width cw[i] equals the width it was measured at (wv[i]),
			 * the placement render would repeat the measurement render under
			 * identical width and environment - only the origin (ix, yy)
			 * differs, and m_pos is parent-relative, so placement is a pure
			 * origin shift. cw[i] != wv[i] (fit-content probes that came out
			 * a different width) still re-renders. EWEB_COLSHIFT_OFF restores
			 * the unconditional re-render. Note col_p counts ACTUAL renders
			 * only: col_m - col_p is the shift-hit count. */
			static int s_colshift_off = -1;
			if (s_colshift_off < 0)
			{
				s_colshift_off = (getenv("EWEB_COLSHIFT_OFF") != NULL) ? 1 : 0;
			}
			if(mforce[i] >= 0)
			{
				if(getenv("EWEB_COLDBG"))
					fprintf(stderr, "[coldbg] place-force kid=%s ix=%d yy=%d fh=%d\n",
						kids[i]->get_attr(_t("class"), 0) ? kids[i]->get_attr(_t("class"), 0) : kids[i]->get_tagName(),
						ix, yy, mforce[i]);
				/* Grown/shrunk main size: park a definite content height for
				 * the placement render (same trick as the row stretch pass) so
				 * nested flex:1 chains and percentage heights resolve against
				 * the flexed box, then restore the author value. */
				html_tag* iht = static_cast<html_tag*>(kids[i]);
				css_length shv = iht->m_css_height;
				css_length fv; fv = (float)mforce[i];
				iht->m_css_height = fv;
				kids[i]->render(ix, yy, cw[i], second_pass);
				iht->m_css_height = shv;
				chh[i] = mbase[i];
			}
			else if (!s_colshift_off && wv[i] == cw[i])
			{
				html_tag* iht = static_cast<html_tag*>(kids[i]);
				iht->m_pos.x += ix;
				iht->m_pos.y += yy;
			}
			else
			{
				if (flex_stats_enabled()) g_flex_col_p++;
				kids[i]->render(ix, yy, cw[i], second_pass);
			}
			yy += chh[i] + row_gap + jgap;
		}

		int used_w = 0;
		for(int i = 0; i < n; i++) if(cw[i] > used_w) used_w = cw[i];
		m_pos.width = width_auto ? (m_display == display_inline_flex ? std::min(avail, used_w) : avail) : avail;
		m_pos.height = cont_h;
		calc_auto_margins(parent_width);
		/* No min-height re-clamp here: cont_h above already applied min-height
		 * unit-converted and, for box-sizing:border-box, shrunk by the padding
		 * and borders. Re-clamping with the raw value grows the CONTENT box by
		 * that padding again - apple.com's column-flex tiles came out too tall,
		 * shoving their bottom:0 artwork down and clipping it. */
		m_pos.move_to(x, y);
		m_pos.x += content_margins_left();
		m_pos.y += content_margins_top();
		return avail + content_margins_left() + content_margins_right();
	}
	bool row_reverse = flex_flag(dir_s, "row-reverse");

	const tchar_t* wrap_s	= get_style_property(_t("flex-wrap"), false, _t("nowrap"));
	bool do_wrap			= flex_flag(wrap_s, "wrap", "wrap-reverse");
	const tchar_t* jc_s		= get_style_property(_t("justify-content"), false, _t("flex-start"));
	const tchar_t* ai_s		= get_style_property(_t("align-items"), false, _t("stretch"));
	int row_gap = 0, col_gap = 0;
	flex_parse_gap(this, avail, row_gap, col_gap);

	std::vector<flex_item> items;
	std::vector<element::ptr> layout_children;
	collect_box_children(this, layout_children);
	for(auto& el : layout_children)
	{
		if(!participates_in_layout(el)) continue;
		element_position ep = el->get_element_position();
		if(ep == element_position_absolute || ep == element_position_fixed) continue;
		if(el->is_white_space())
		{
			/* Whitespace separates words *inside* an anonymous text run; on its
			 * own (source formatting between element siblings) it is no box. */
			if(!items.empty() && !items.back().run.empty())
			{
				items.back().run.push_back(el);
			}
			continue;
		}
		if(el->get_display() == display_inline_text)
		{
			/* contiguous text boxifies into ONE anonymous flex item */
			if(!items.empty() && !items.back().run.empty())
			{
				items.back().run.push_back(el);
			}
			else
			{
				flex_item it;
				it.el		= el;
				it.run.push_back(el);
				it.grow		= 0;
				it.shrink	= 1;
				it.base		= 0;
				it.has_main	= false;
				it.main		= 0;
				it.cross	= 0;
				it.ml = it.mr = it.mt = it.mb = 0;
				it.aml = it.amr = false;
				it.order	= 0;
				it.align_self = 0;
				items.push_back(it);
			}
			continue;
		}

		/* CSS blockifies flex items: inline-level boxes become block-level */
		switch(el->get_display())
		{
		case display_inline:		el->set_display(display_block);		break;
		case display_inline_block:	el->set_display(display_block);		break;
		case display_inline_table:	el->set_display(display_table);		break;
		case display_inline_flex:	el->set_display(display_flex);		break;
		case display_inline_grid:	el->set_display(display_grid);		break;
		default:						break;
		}

		flex_item it;
		it.el		= el;
		it.grow		= 0;
		it.shrink	= 1;
		it.base		= 0;
		it.has_main	= false;
		it.main		= 0;
		it.cross	= 0;
		it.ml = el->margin_left();
		it.mr = el->margin_right();
		it.mt = el->margin_top();
		it.mb = el->margin_bottom();
		/* Auto margins on a flex item are the CONTAINER's to resolve (they
		 * absorb leftover free space after flexing). Left alone the item's own
		 * render() runs calc_auto_margins against its own width and the
		 * resolved value feeds the next pass' base size - a positive feedback
		 * loop that walked w3.org's nav button (margin-inline-start:auto)
		 * ~1000px further right on every relayout until the menu ul sat at
		 * x=15000, off screen. Track them and zero them for packing. */
		{
			html_tag* iht = static_cast<html_tag*>(el);
			it.aml = iht->m_css_margins.left.is_predefined();
			it.amr = iht->m_css_margins.right.is_predefined();
		}
		if(it.aml) it.ml = 0;
		if(it.amr) it.mr = 0;

		const tchar_t* v = el->get_style_property(_t("order"), false, _t("0"));
		it.order = v ? atoi(v) : 0;

		/* align-self: per-item cross-axis override of the container's
		 * align-items; the initial "auto" computes to the parent's value and is
		 * resolved at placement. */
		it.align_self = el->get_style_property(_t("align-self"), false, _t("auto"));

		const tchar_t* sh = el->get_style_property(_t("flex"), false, 0);
		bool basis_set = false;
		if(sh)
		{
			/* Tokenise instead of sscanf: `%f %f %f` cannot tell `flex:0 0`
			 * (basis 0%) from `flex:0 0 auto` (basis auto, i.e. fall back to the
			 * specified width). The w3.org nav avatar is `flex:0 0 auto` +
			 * `width:2rem`; reading it as basis 0 collapsed the circle to 0px. */
			tstring ssh = sh;
			std::vector<tstring> tok;
			for(size_t p = 0; p < ssh.length();)
			{
				while(p < ssh.length() && (ssh[p] == _t(' ') || ssh[p] == _t('\t'))) p++;
				size_t q = p;
				while(q < ssh.length() && ssh[q] != _t(' ') && ssh[q] != _t('\t')) q++;
				if(q > p) tok.push_back(ssh.substr(p, q - p));
				p = q;
			}
			float g = 0, s = 1;
			if(tok.size() >= 1) g = (float)atof(tok[0].c_str());
			if(tok.size() >= 2) s = (float)atof(tok[1].c_str());
			it.grow = g;
			it.shrink = s;
			bool basis_auto = (tok.size() >= 3);
			if(tok.size() >= 3)
			{
				css_length bl;
				bl.fromString(tok[2].c_str());
				if(!bl.is_predefined())
				{
					it.base = get_document()->cvt_units(bl, el->get_font_size(), avail) + it.ml + it.mr;
					it.has_main = true;
					basis_set = true;
					basis_auto = false;
				}
			}
			if(!basis_set && !basis_auto)
			{
				/* The flex shorthand resets flex-basis to 0% when it is omitted
				 * (`flex:1` == `1 1 0%`), unlike the longhand's auto. Falling back
				 * to width made `.seed-row input{flex:1;width:100%}` measure a
				 * 100%-of-container base and overflow the row. */
				it.base = it.ml + it.mr;
				it.has_main = true;
				basis_set = true;
			}
		}
		v = el->get_style_property(_t("flex-grow"), false, 0);
		if(v) it.grow = (float)atof(v);
		v = el->get_style_property(_t("flex-shrink"), false, 0);
		if(v) it.shrink = (float)atof(v);
		v = el->get_style_property(_t("flex-basis"), false, 0);
		if(v && !flex_flag(v, "auto", "content"))
		{
			css_length bl;
			bl.fromString(v);
			if(!bl.is_predefined())
			{
				it.base = get_document()->cvt_units(bl, el->get_font_size(), avail) + it.ml + it.mr;
				it.has_main = true;
				basis_set = true;
			}
		}
		css_length cw = el->get_css_width();
		/* css_units_none means "no explicit width" (auto / unset). A default-constructed
		 * css_length has is_predefined()==false yet units none and value 0 — that is what
		 * text nodes and other never-width-styled items report. Treating it as an explicit
		 * 0 width collapsed them (e.g. the text inside a `display:flex` nav-link measured
		 * base=0 and was never rendered). Require a real unit before using width as base.
		 * A specified flex-basis (shorthand third component or longhand) wins over width
		 * for the base size, per spec; width only supplies it when the basis is auto —
		 * otherwise `flex:1 1 0` + `width:100%` items (primer PageLayout columns) would
		 * each fill a flex line and wrap into a vertical stack. */
		if(!basis_set && !cw.is_predefined() && cw.units() != css_units_none)
		{
			it.base = get_document()->cvt_units(cw, el->get_font_size(), avail) + it.ml + it.mr;
			it.has_main = true;
			/* the resolved base is the hypothetical main size: clamp it by
			 * max-width before packing/flexing (§9.7), margins stay outside */
			int bw = it.base - (it.ml + it.mr);
			flex_clamp_main_by_max_width(el, bw, avail);
			it.base = bw + it.ml + it.mr;
		}
		items.push_back(it);
	}

	/* drop trailing separators; a whitespace-only run is not an item */
	for(size_t i = items.size(); i-- > 0;)
	{
		if(items[i].run.empty()) continue;
		while(!items[i].run.empty() && items[i].run.back()->is_white_space())
		{
			items[i].run.pop_back();
		}
		if(items[i].run.empty()) items.erase(items.begin() + i);
	}

	if(items.empty())
	{
		m_pos.width = avail;
		/* An empty container still honours its own specified block size: the
		 * height/min-height/max-height resolution is independent of item
		 * content (css-flexbox 9.2). Pinning the height to 0 here collapsed
		 * `display:flex;height:100%` spacers and bypassed every min/max clamp
		 * (probe: empty flex in a 300px wrapper measured 0). */
		{
			int h = 0;
			m_pos.height = get_predefined_height(h) ? border_box_content_height(h) : 0;
			/* Cap before the min floor: on a min>max conflict the min wins. */
			{
				int mxh = content_box_max_height();
				if(mxh >= 0 && m_pos.height > mxh) m_pos.height = mxh;
			}
			if(!m_css_min_height.is_predefined() && m_css_min_height.units() != css_units_none)
			{
				int mh = get_document()->cvt_units(m_css_min_height, m_font_size, 0);
				if(m_box_sizing == box_sizing_border_box)
					mh -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
				if(mh > m_pos.height) m_pos.height = mh;
			}
		}
		calc_auto_margins(parent_width);
		return ret_width + content_margins_left() + content_margins_right();
	}

	std::stable_sort(items.begin(), items.end(),
			[](const flex_item& a, const flex_item& b){ return a.order < b.order; });

	// measure the preferred main size of flexible items
	for(auto& it : items)
	{
		if(!it.has_main)
		{
			if(!it.run.empty())
			{
				/* max-content: all words plus separators on one line.
				 * Measure via get_content_size (m_size): m_pos.width is only
				 * written once the run is placed, so width() is stale here. */
				int w = 0;
				for(size_t k = 0; k < it.run.size(); k++)
				{
					litehtml::size sz;
					it.run[k]->get_content_size(sz, avail);
					w += sz.width;
				}
				it.base = w + it.ml + it.mr;
			}
			else
			{
				/* pin auto margins to their packed value so the item's own
				 * calc_auto_margins cannot re-resolve them against its own
				 * width (feedback loop, see collection note) */
				html_tag* mht = static_cast<html_tag*>(it.el);
				css_length sml = mht->m_css_margins.left, smr = mht->m_css_margins.right;
				if(it.aml){ css_length v; v = (float)it.ml; mht->m_css_margins.left = v; }
				if(it.amr){ css_length v; v = (float)it.mr; mht->m_css_margins.right = v; }
				if (flex_stats_enabled()) g_flex_row_m++;
				it.base = it.el->render(0, 0, avail, second_pass);
				mht->m_css_margins.left = sml;
				mht->m_css_margins.right = smr;
				/* block-level containers fill the available width (block
				 * semantics); recover the content preferred width so the flex
				 * base size is max-content, as the spec requires. A nested flex
				 * container is the same case: render_flex reports its PACKED
				 * width, which a flex:1 child stretches to the whole line, so
				 * github's header topRow (toggle slot flex:1 + 32px logo) and
				 * the nav menu next to it both claimed the full bar and were
				 * shrunk 50/50, centring the logo. */
				litehtml::style_display d = it.el->get_display();
				if(!it.el->is_replaced() &&
				   (d == litehtml::display_block || d == litehtml::display_list_item ||
				    d == litehtml::display_flex || d == litehtml::display_grid))
				{
					litehtml::css_length iw = it.el->get_css_width();
					if(iw.is_predefined() || iw.units() == litehtml::css_units_none)
					{
						int pw = preferred_content_width(it.el);
						if(pw > 0) it.base = pw + it.ml + it.mr;
					}
				}
			}
			/* Clamp the content-derived base of auto-width items by max-width as
			 * well: the explicit-width path above clamps at §9.7 step 5, but an
			 * auto-width item carrying max-width:100% (github's Box_2__zaRucd
			 * readme column, whose max-content is a ~15000px nowrap <pre>/table)
			 * kept the unclamped content base, overflowed the 904px row and pushed
			 * the centred article to x=7270, off screen -> blank README body. */
			{
				int bw = it.base - (it.ml + it.mr);
				flex_clamp_main_by_max_width(it.el, bw, avail);
				it.base = bw + it.ml + it.mr;
			}
		}
		if(it.base < it.ml + it.mr) it.base = it.ml + it.mr;
	}

	/* An inline-flex atom sizes to its content (max-content), so resolve its
	 * own avail from the items before packing: packing first at the line's
	 * avail bakes the justify-content lead into the used width, which then
	 * widens the atom and shifts its label off the padding edge. */
	if(width_auto && m_display == display_inline_flex && !items.empty())
	{
		int intrinsic = 0;
		for(size_t i = 0; i < items.size(); i++) intrinsic += items[i].base;
		intrinsic += col_gap * (int)(items.size() - 1);
		avail = intrinsic;
	}

	// break into flex lines
	std::vector<std::vector<int> > lines;
	{
		std::vector<int> cur;
		int used = 0;
		for(size_t i = 0; i < items.size(); i++)
		{
			if(do_wrap && !cur.empty() &&
					used + items[i].base + (int)cur.size() * col_gap > avail)
			{
				lines.push_back(cur);
				cur.clear();
				used = 0;
			}
			cur.push_back((int)i);
			used += items[i].base;
		}
		if(!cur.empty()) lines.push_back(cur);
	}

	int bottom = 0;
	int used_width = 0;

	/* Render a non-run item at its resolved main size while telling the item
	 * that its percentage padding/margin/borders resolve against THIS
	 * container's content width: per spec a flex item's containing block is
	 * the flex container content box, never the item's own used size. Without
	 * the override w3.org's `.component--columns > ul li { padding:1.5% }`
	 * resolved against the shrunken item while the ul's matching
	 * `margin:-1.5%` resolved against the container, netting a negative lead
	 * that drifted the whole first column under the container's overflow
	 * clip. Only percentage outline lengths observe the override (cvt_units
	 * ignores the width base for absolute units), so the item's internal
	 * layout is untouched. */
	auto render_item = [&](flex_item& it, int ix, int iy)
	{
		html_tag* ht = static_cast<html_tag*>(it.el);
		int saved = ht->m_pct_cb_width;
		ht->m_pct_cb_width = avail;
		css_length sml = ht->m_css_margins.left, smr = ht->m_css_margins.right;
		if(it.aml){ css_length v; v = (float)it.ml; ht->m_css_margins.left = v; }
		if(it.amr){ css_length v; v = (float)it.mr; ht->m_css_margins.right = v; }
		if (flex_stats_enabled()) g_flex_row_p++;
		it.el->render(ix, iy, it.main, second_pass);
		/* A replaced/form-widget item's own render() sizes the face from its
		 * intrinsic metrics and would discard the flexed main size, leaving a
		 * flex:1 <input> drawn at its default width while the NEXT item is
		 * placed at the far edge of the (invisible) grown box - the search-bar
		 * idiom's detached button. Re-assert the flexed inner main size so the
		 * widget fills its track. Grow-0 replaced items get main==base, a no-op. */
		if(it.el->is_replaced())
		{
			int inner = it.main - it.ml - it.mr;
			if(inner > 0) ht->m_pos.width = inner;
		}
		ht->m_css_margins.left = sml;
		ht->m_css_margins.right = smr;
		ht->m_pct_cb_width = saved;
	};

	/* A flex container with a definite cross size (e.g. height:100vh) must give
	 * its single flex line that height, otherwise align-items centers within
	 * the tallest item and the container box (and its background) collapses. */
	int fixed_h = 0;
	bool has_fixed_h = !m_css_height.is_predefined() && m_css_height.units() != css_units_none;
	if(has_fixed_h)
	{
		if(m_css_height.units() == css_units_percentage)
		{
			/* A percentage height resolves against a parent with a definite
			 * height only (w3.org's .card{height:100%} inside a stretched
			 * flex-row li: the stretch pass parks a definite px height on
			 * the li, so the card can fill the row and its last text rows
			 * stop hanging under the row's overflow clip). Auto-height
			 * parents keep the CSS fallback: percentage behaves as auto,
			 * never against a stale pass value.
			 * Resolve through the parent's SPECIFIED height first: while the
			 * parent is still laying out its children its m_pos.height is 0,
			 * which zeroed workspace.google.com's nav{height:100%} inside the
			 * 64px header row and dropped every menu label 16px too low. */
			int spec_h = 0;
			if(get_predefined_height(spec_h))
			{
				fixed_h = spec_h;
			}
			else
			{
				/* get_predefined_height walks the whole percentage chain and
				 * returns false only when no ancestor supplies a definite
				 * height, so per the CSS fallback the percentage computes to
				 * auto and the container must be content-driven. The old
				 * `else if(!p->get_css_height().is_predefined())` branch instead
				 * resolved against the parent's m_pos.height -- which is 0 while
				 * an indefinite (percentage-height) parent is still laying out --
				 * collapsing Pinterest's height:100% signup wrapper chain to zero
				 * and dropping the 913px card over the footer. A parent with a
				 * definite SPECIFIED height is already handled by the
				 * get_predefined_height branch above (workspace.google.com nav). */
				has_fixed_h = false;
			}
		}
		else
		{
			fixed_h = get_document()->cvt_units(m_css_height, m_font_size, 0);
		}
		if(has_fixed_h && m_box_sizing == box_sizing_border_box)
		{
			fixed_h -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
		}
		if(fixed_h < 0) fixed_h = 0;
	}
	/* min-height is just as definite a cross size as height for a single flex
	 * line: apple.com's .tile-wrapper{min-height:var(--hero-content-height)}
	 * must stretch .tile-content to the full tile so the column inside can
	 * push its copy to the bottom (justify-content:flex-end/space-between). */
	int cont_min_h = 0;
	if(!m_css_min_height.is_predefined() && m_css_min_height.units() != css_units_none)
	{
		cont_min_h = get_document()->cvt_units(m_css_min_height, m_font_size, 0);
		if(m_box_sizing == box_sizing_border_box)
		{
			cont_min_h -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
		}
		if(cont_min_h < 0) cont_min_h = 0;
	}

	for(size_t li = 0; li < lines.size(); li++)
	{
		std::vector<int>& line = lines[li];

		int sum = 0;
		float total_grow = 0, total_shrink = 0;
		for(size_t i = 0; i < line.size(); i++)
		{
			flex_item& it = items[line[i]];
			sum += it.base;
			total_grow += it.grow;
			total_shrink += it.shrink * (float)it.base;
		}

		int col_gaps = col_gap * (int)(line.size() ? line.size() - 1 : 0);
		int free = avail - sum - col_gaps;
		if(free > 0 && total_grow > 0)
		{
			for(size_t i = 0; i < line.size(); i++)
			{
				flex_item& it = items[line[i]];
				it.main = it.base + (int)((float)free * it.grow / total_grow);
				/* §9.7: clamp the grown main size by max-width (margins are
				 * part of the outer size the clamp applies to only for
				 * border-box, which the helper already accounts for) */
				int mw = it.main - (it.ml + it.mr);
				flex_clamp_main_by_max_width(it.el, mw, avail);
				it.main = mw + it.ml + it.mr;
			}
			free = 0;
		}
		else if(free < 0 && total_shrink > 0)
		{
			/* Resolve flexible lengths (CSS Flexbox §9.7): shrink, clamp every
			 * item that fell below its minimum, FREEZE those and redistribute the
			 * shortfall over the rest until nothing else violates. A single pass
			 * left github's header 171px over budget: the nav was clamped at
			 * its nowrap content but the width:100% CTA box kept the share it
			 * had been dealt before the clamp and pushed Sign in/up off screen. */
			std::vector<int>  minc(line.size(), 0);
			std::vector<bool> frozen(line.size(), false);
			for(size_t i = 0; i < line.size(); i++)
			{
				flex_item& it = items[line[i]];
				/* automatic minimum size: never below min-content */
				int mc = 0;
				if(!it.run.empty())
				{
					for(size_t k = 0; k < it.run.size(); k++)
					{
						litehtml::size sz;
						it.run[k]->get_content_size(sz, avail);
						if(sz.width > mc) mc = sz.width;
					}
				}
				else
				{
					/* a specified min-width replaces the automatic minimum
					 * (CSS Flexbox §4.5): 0 lets the item shrink freely,
					 * max-content pins it at its preferred width */
					int emw = flex_explicit_min_width(it.el);
					mc = emw >= 0 ? emw : flex_min_content(it.el);
				}
				mc += it.ml + it.mr;
				if(mc < it.ml + it.mr) mc = it.ml + it.mr;
				minc[i] = mc;
				it.main = it.base;
				if(it.shrink <= 0) frozen[i] = true;
			}
			for(size_t iter = 0; iter <= line.size(); iter++)
			{
				int   used = col_gaps;
				float scaled = 0;
				for(size_t i = 0; i < line.size(); i++)
				{
					flex_item& it = items[line[i]];
					if(frozen[i]) used += it.main;
					else { used += it.base; scaled += it.shrink * (float)it.base; }
				}
				int over = used - avail;
				if(over <= 0 || scaled <= 0) break;
				bool violated = false;
				for(size_t i = 0; i < line.size(); i++)
				{
					if(frozen[i]) continue;
					flex_item& it = items[line[i]];
					int sh = (int)((float)over * it.shrink * (float)it.base / scaled);
					it.main = it.base - sh;
					if(it.main < minc[i]) { it.main = minc[i]; frozen[i] = true; violated = true; }
				}
				if(!violated) break;
			}
			free = 0;
		}
		else
		{
			for(size_t i = 0; i < line.size(); i++)
			{
				items[line[i]].main = items[line[i]].base;
			}
		}
		if(free < 0) free = 0;
		if(flexdbg_enabled())
		{
			const tchar_t* ccls = get_attr(_t("class"), 0);
			fprintf(stderr, "[flexdbg] cont cls=%s avail=%d sum=%d free=%d tgrow=%f tshrink=%f n=%d\n",
				ccls ? ccls : _t("-"), avail, sum, free, total_grow, total_shrink, (int)line.size());
			for(size_t i = 0; i < line.size(); i++)
			{
				flex_item& it = items[line[i]];
				const tchar_t* icls = it.el->get_attr(_t("class"), 0);
				const tchar_t* fsh = it.el->get_style_property(_t("flex"), false, 0);
				const tchar_t* fgw = it.el->get_style_property(_t("flex-grow"), false, 0);
				const tchar_t* fbs = it.el->get_style_property(_t("flex-basis"), false, 0);
				css_length cwv = it.el->get_css_width();
				fprintf(stderr, "[flexdbg]   item cls=%s grow=%f shrink=%f base=%d hasmain=%d main=%d | flex=%s grow=%s basis=%s width=%f/%d\n",
					icls ? icls : _t("-"), it.grow, it.shrink, it.base, (int)it.has_main, it.main,
					fsh ? fsh : _t("-"), fgw ? fgw : _t("-"), fbs ? fbs : _t("-"), (float)cwv.val(), (int)cwv.units());
			}
		}

		/* auto margins absorb leftover free space before justify-content */
		{
			int na = 0;
			for(size_t i = 0; i < line.size(); i++)
			{
				if(items[line[i]].aml) na++;
				if(items[line[i]].amr) na++;
			}
			if(na > 0 && free > 0)
			{
				int share = free / na;
				for(size_t i = 0; i < line.size(); i++)
				{
					flex_item& it = items[line[i]];
					if(it.aml){ it.ml += share; it.main += share; }
					if(it.amr){ it.mr += share; it.main += share; }
				}
				free = 0;
			}
		}

		// lay the items out at their final main size to learn cross sizes
		int line_cross = 0;
		for(size_t i = 0; i < line.size(); i++)
		{
			flex_item& it = items[line[i]];
			if(!it.run.empty())
			{
				/* wrap the run at the resolved main size so its height feeds line_cross */
				int inner = it.main - it.ml - it.mr;
				if(inner < 0) inner = 0;
				it.cross = flex_run_wrap(it.run, inner, false, 0, 0) + it.mt + it.mb;
			}
			else
			{
				render_item(it, 0, 0);
				/* Cross size is the item's OUTER (margin-box) height. Content-box
				 * only under-measured padded items (w3.org's card li carries
				 * padding:1.5%): the line then came out shorter than the items it
				 * packed, the items' padding spilled past the row box, and an
				 * overflow:hidden ancestor (.component--columns) sliced the last
				 * text rows of every card in half. */
				it.cross = it.el->get_position().height + it.mt + it.mb
					+ it.el->padding_top() + it.el->padding_bottom()
					+ it.el->border_top() + it.el->border_bottom();
			}
			if(it.cross > line_cross) line_cross = it.cross;
		}

		/* a single line in a definite-height container fills it, so align-items
		 * centers within the container rather than the tallest item */
		int line_h = line_cross;
		if(lines.size() == 1)
		{
			if(has_fixed_h && fixed_h > line_cross) line_h = fixed_h;
			if(cont_min_h > line_h) line_h = cont_min_h;
		}

		// main-axis packing of the leftover space
		int lead = 0, jgap = 0;
		if(flex_flag(jc_s, "center"))
		{
			lead = free / 2;
		}
		else if(flex_flag(jc_s, "flex-end", "end"))
		{
			lead = free;
		}
		else if(flex_flag(jc_s, "space-between") && line.size() > 1)
		{
			jgap = free / (int)(line.size() - 1);
		}
		else if(flex_flag(jc_s, "space-around") && !line.empty())
		{
			jgap = free / (int)line.size();
			lead = jgap / 2;
		}

		std::vector<int> xs(line.size());
		{
			int xoff = lead;
			for(size_t i = 0; i < line.size(); i++)
			{
				xs[i] = xoff;
				xoff += items[line[i]].main + col_gap + jgap;
			}
			if(row_reverse)
			{
				int total = xoff - col_gap - jgap;
				for(size_t i = 0; i < line.size(); i++)
				{
					xs[i] = avail - total + (total - xs[i] - items[line[i]].main);
				}
			}
		}

		for(size_t i = 0; i < line.size(); i++)
		{
			flex_item& it = items[line[i]];
			int iy = 0;
			bool is_run = !it.run.empty();
			bool placed = false;
			/* align-self overrides the container's align-items for this item;
			 * "auto" (and anonymous runs, which carry no align_self) fall back
			 * to the container value. */
			const tchar_t* eff_ai = (it.align_self && !flex_flag(it.align_self, "auto"))
				? it.align_self : ai_s;
			css_length ch = it.el->get_css_height();
			if(!is_run && flex_flag(eff_ai, "stretch", "normal") && ch.is_predefined())
			{
				iy = 0;
				/* True stretch: give the item a definite height for the duration
				 * of its placement render so percentage-height children (w3.org's
				 * nav links carry height:100%) resolve against the stretched box
				 * and center their content in it. Writing m_pos.height directly
				 * either got wiped by the render or leaked into the next pass'
				 * measurement and ratcheted the row taller every relayout. */
				html_tag* sht = static_cast<html_tag*>(it.el);
				css_length shv = sht->m_css_height;
				/* Stretch sizes the item's OUTER box to the line: the forced
				 * content height must give back margins AND padding/borders,
				 * else the stretched item overgrows the line by exactly its
				 * padding and the row's overflow clip eats its last rows.
				 * border-box items take m_css_height as the border box, so only
				 * the margins come off for them. */
				int fh = line_h - it.mt - it.mb;
				if(sht->get_box_sizing() != box_sizing_border_box)
				{
					fh -= it.el->padding_top() + it.el->padding_bottom()
						+ it.el->border_top() + it.el->border_bottom();
				}
				if(fh < 0) fh = 0;
				css_length fv; fv = (float)fh;
				sht->m_css_height = fv;
				render_item(it, xs[i], bottom + iy);
				sht->m_css_height = shv;
				it.cross = line_h;
				/* The generic placement render below must NOT run again: it
				 * would re-layout the item without the forced height and undo
				 * everything the stretched render arranged (apple.com's column
				 * .tile-content lost its justify-content:flex-end anchoring). */
				placed = true;
			}
			else if(flex_flag(eff_ai, "center"))
			{
				iy = (line_h - it.cross) / 2;
			}
			else if(flex_flag(eff_ai, "flex-end", "end"))
			{
				iy = line_h - it.cross;
			}
			if(is_run)
			{
				/* place every word of the run; coordinates are relative to this
				 * flex container's content-box origin (m_pos already holds that
				 * origin): adding m_pos.x again would double-count the container's
				 * own offset during the recursive draw pass. */
				int inner = it.main - it.ml - it.mr;
				if(inner < 0) inner = 0;
				flex_run_wrap(it.run, inner, true, xs[i] + it.ml, bottom + iy + it.mt);
			}
			else if(!placed)
			{
				/* The cross-size pass above already rendered this item at
				 * the SAME width (it.main) under the SAME environment
				 * (pinned margins, m_pct_cb_width) - only the origin
				 * differs. m_pos is parent-relative (children receive
				 * line-context coordinates that start from 0), so placing
				 * the item is a pure origin shift of its own m_pos; the
				 * whole subtree layout stays valid untouched.
				 * EWEB_FLEXSHIFT_OFF restores the re-render. */
				static int s_flexshift_off = -1;
				if (s_flexshift_off < 0)
				{
					s_flexshift_off = (getenv("EWEB_FLEXSHIFT_OFF") != NULL) ? 1 : 0;
				}
				if (s_flexshift_off)
				{
					render_item(it, xs[i], bottom + iy);
				}
				else
				{
					html_tag* iht = static_cast<html_tag*>(it.el);
					iht->m_pos.x += xs[i];
					iht->m_pos.y += bottom + iy;
				}
			}
		}

		/* The line's contribution to the container's used width is the packed
		 * content only: the justify-content lead (and the extra space-around /
		 * space-evenly gaps) is free space inside THIS container, so reporting
		 * it would inflate every shrink-to-fit ancestor (rokid.com's absolutely
		 * positioned hero copy box sized to avail/2 + content/2 instead of to
		 * its content, throwing the centred button row off the logo axis). */
		int line_used = 0;
		for(size_t i = 0; i < line.size(); i++)
		{
			line_used += items[line[i]].main;
			if(i + 1 < line.size()) line_used += col_gap;
		}
		if(line_used > used_width) used_width = line_used;

		bottom += line_cross;
		if(li + 1 < lines.size()) bottom += row_gap;
	}

	/* width_auto: size to the container (block) or the used content (inline-flex).
	 * explicit width: avail already holds the resolved content width (calc_width
	 * minus padding/borders for border-box, capped by max-width). Assigning it here
	 * is essential — m_pos.clear() zeroed m_pos.width and the explicit branch above
	 * only set `avail`, so without this an explicit-width flex container renders 0
	 * wide (e.g. a nested `.global-nav ul { width:100% }`). */
	m_pos.width = width_auto ? (m_display == display_inline_flex ? std::min(avail, used_width) : avail) : avail;
	/* A declared height is the box height: content that does not fit overflows
	 * (and is clipped by overflow:hidden), it must NOT stretch the box. Taking
	 * max(bottom, fixed_h) let apple.com's global nav links (height:44px,
	 * white-space:nowrap) grow to 90-117px around an oversized inner icon,
	 * which stacked the nav into overlapping bands instead of one 44px row. */
	m_pos.height = has_fixed_h ? fixed_h : bottom;
	/* CSS sizing-4 §4: a flex container carrying `aspect-ratio` with an auto
	 * block size takes its preferred height from the inline size. The laid-out
	 * content height (`bottom`) is the automatic minimum, so only ever grow -
	 * never shrink - or the items would clip. An explicit height keeps
	 * precedence. Applied before the min/max clamps below so those still win. */
	if(!has_fixed_h && m_pos.width > 0)
	{
		double ar = aspect_ratio();
		if(ar > 0.0)
		{
			int ah = (int)(m_pos.width / ar + 0.5);
			if(ah > m_pos.height) m_pos.height = ah;
		}
	}
	calc_auto_margins(parent_width);

	/* m_pos.height is the CONTENT height, so min-height has to be unit-converted
	 * and - for box-sizing:border-box - shrunk by the padding and borders before
	 * it is compared. Clamping with the raw value made apple.com's .tile-wrapper
	 * (min-height:var(--hero-content-height); box-sizing:border-box;
	 * padding:61px 0 69px) 130px too tall: its absolutely positioned bottom:0
	 * hero art then sat 130px lower than in Safari and was clipped by the tile's
	 * overflow:clip, and every section below shifted down with it. */
	int min_height = 0;
	if(!m_css_min_height.is_predefined() && m_css_min_height.units() != css_units_none)
	{
		min_height = get_document()->cvt_units(m_css_min_height, m_font_size, 0);
		if(m_box_sizing == box_sizing_border_box)
		{
			min_height -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
		}
		if(min_height < 0) min_height = 0;
	}
	/* Cap before the min floor: on a min>max conflict the min wins. */
	{
		int mxh = content_box_max_height();
		if(mxh >= 0 && m_pos.height > mxh) m_pos.height = mxh;
	}
	if(min_height > m_pos.height)
	{
		m_pos.height = min_height;
	}

	m_pos.move_to(x, y);
	m_pos.x += content_margins_left();
	m_pos.y += content_margins_top();

	if(used_width > ret_width) ret_width = used_width;
	ret_width += content_margins_left() + content_margins_right();
	return ret_width;
}

/*
 * Grid (row-major) layout subset: explicit column tracks from
 * grid-template-columns (lengths, percentages, fr, auto, repeat(n, ...)),
 * auto rows sized to the tallest item, plus gap/row-gap/column-gap.
 * Anything else degrades to block flow, which is what an implicit
 * single-column grid would produce anyway.
 */

namespace litehtml
{
	struct grid_track
	{
		bool	is_fixed = false;
		int		fixed_w = 0;
		float	fr = 1;
		int		min_w = 0;			// minmax() lower bound, used by repeat(auto-fill)
		bool	is_content = false;	// min-content / max-content track
		bool	content_min = false;	// true = min-content, false = max-content
		bool	is_auto = true;		// 'auto' (or implicit) - content-sized; columns treat it as 1fr,
									// rows must NOT: 'auto 1fr' gives the fr row all the leftover
	};
}

/* the embedded STL string has no rfind */
static size_t str_rfind(const tstring& s, char c)
{
	for(int i = (int)s.length() - 1; i >= 0; i--)
	{
		if(s[(size_t)i] == c) return (size_t)i;
	}
	return tstring::npos;
}

static void grid_parse_tracks(const tchar_t* spec, int avail, int font_size, document* doc,
		std::vector<grid_track>& tracks, int col_gap = 0)
{
	// split on spaces outside parentheses
	std::vector<tstring> toks;
	tstring cur;
	int depth = 0;
	for(const tchar_t* p = spec; ; p++)
	{
		char c = *p;
		if(c == '(') depth++;
		if(c == ')') depth--;
		if(c == 0 || ((c == ' ' || c == '\t') && depth == 0))
		{
			if(!cur.empty())
			{
				toks.push_back(cur);
				cur.clear();
			}
			if(c == 0) break;
			continue;
		}
		cur += c;
	}

	for(size_t i = 0; i < toks.size(); i++)
	{
		tstring t = toks[i];
		/* Functional notation may contain spaces after the comma, e.g.
		 * 'repeat(auto-fill, minmax(10.625rem, 1fr))': the depth-0 split
		 * broke it into unbalanced fragments, so re-join until the parens
		 * balance again. */
		for(int depth = 0; ; )
		{
			int bal = 0;
			for(size_t k = 0; k < t.length(); k++)
			{
				if(t[k] == _t('(')) bal++;
				else if(t[k] == _t(')')) bal--;
			}
			depth = bal;
			if(depth <= 0 || i + 1 >= toks.size()) break;
			t += _t(' ');
			t += toks[++i];
		}
		if(t.substr(0, 7) == _t("repeat("))
		{
			int count = atoi(t.c_str() + 7);
			size_t cpos = t.find(_t(','));
			size_t epos = str_rfind(t, ')');
			if(cpos != tstring::npos && epos != tstring::npos && epos > cpos)
			{
				tstring inner = t.substr(cpos + 1, epos - cpos - 1);
				std::vector<grid_track> sub;
				grid_parse_tracks(inner.c_str(), avail, font_size, doc, sub, col_gap);
				if(count <= 0)
				{
					/* repeat(auto-fill | auto-fit, ...): fit as many columns of
					 * the track minimum as the row allows, like Chrome does for
					 * tile grids (minmax(L, 1fr) auto-fill). */
					if((t.substr(7, 9) == _t("auto-fill") || t.substr(7, 8) == _t("auto-fit")) &&
						(t.length() > 16 ? (t[16] == _t(',') || t[16] == _t(' ')) : true))
					{
						int minw = 0;
						if(!sub.empty())
						{
							minw = sub[0].min_w > 0 ? sub[0].min_w : (sub[0].is_fixed ? sub[0].fixed_w : 0);
						}
						if(minw <= 0) minw = 100;
						count = (avail + col_gap) / (minw + col_gap);
						if(count < 1) count = 1;
					}
				}
				for(int r = 0; r < count; r++)
					for(size_t s = 0; s < sub.size(); s++)
						tracks.push_back(sub[s]);
			}
			continue;
		}

		/* Line names ('[full-start]') are not tracks, and 'none' declares no
		 * explicit tracks at all: both used to fall through as an fr track. */
		if(t.empty() || t == _t("none")) continue;
		if(t[0] == _t('['))
		{
			while(t.find(_t(']')) == tstring::npos && i + 1 < toks.size()) t = toks[++i];
			continue;
		}

		grid_track tr;
		tr.is_fixed = false;
		tr.fixed_w = 0;
		tr.fr = 1;
		tr.min_w = 0;
		tr.is_auto = false;
		size_t fl = str_rfind(t, 'f');
		if(fl != tstring::npos && fl == t.length() - 2 && t.substr(fl) == _t("fr"))
		{
			tr.fr = (float)atof(t.c_str());
			if(tr.fr <= 0) tr.fr = 1;
		}
		else if(t == _t("auto"))
		{
			tr.fr = 1;
			tr.is_auto = true;
		}
		else if(t.substr(0, 7) == _t("minmax("))
		{
			size_t cpos = t.find(_t(','));
			size_t epos = str_rfind(t, ')');
			if(cpos != tstring::npos && epos != tstring::npos)
			{
				/* Remember the lower bound so repeat(auto-fill) can count how
				 * many tracks fit; the upper bound still drives the width. */
				tstring mint = t.substr(7, cpos - 7);
				trim(mint);
				if(mint != _t("auto") && mint != _t("min-content") && mint != _t("max-content"))
				{
					css_length ml;
					ml.fromString(mint.c_str());
					if(!ml.is_predefined())
					{
						int mv = doc->cvt_units(ml, font_size, avail);
						if(mv > 0) tr.min_w = mv;
					}
				}
				tstring maxt = t.substr(cpos + 1, epos - cpos - 1);
				std::vector<grid_track> sub;
				grid_parse_tracks(maxt.c_str(), avail, font_size, doc, sub, col_gap);
				/* Keep the parsed lower bound: assigning the max-track below
				 * wholesale would drop it, and repeat(auto-fill, minmax(L,1fr))
				 * needs L to count how many columns fit (without it the count
				 * fell back to 100px and produced too many narrow tracks). */
				int lower = tr.min_w;
				if(!sub.empty())
				{
					tr = sub[0];
				}
				if(lower > 0)
					tr.min_w = lower;
				else if(tr.min_w <= 0 && tr.is_fixed)
					tr.min_w = tr.fixed_w;
			}
		}
		else if(!t.empty() && t[t.length() - 1] == _t('%'))
		{
			tr.is_fixed = true;
			tr.fixed_w = avail * atoi(t.c_str()) / 100;
			tr.min_w = tr.fixed_w;
		}
		else if(t == _t("min-content") || t == _t("max-content"))
		{
			tr.is_fixed = false;
			tr.fixed_w = 0;
			tr.fr = 0;
			tr.is_content = true;
			tr.content_min = (t == _t("min-content"));
		}
		else
		{
			css_length l;
			l.fromString(t.c_str());
			if(!l.is_predefined() && l.units() != css_units_none)
			{
				tr.is_fixed = true;
				tr.fixed_w = doc->cvt_units(l, font_size, avail);
				tr.min_w = tr.fixed_w;
			}
			else
			{
				/* fit-content(), masonry, subgrid, ...: content-size it */
				tr.is_auto = true;
			}
		}
		tracks.push_back(tr);
	}
}

/* grid-column / grid-row explicit placement -------------------------------
 * Google's Grid_column places items with grid-column-start:<line> and
 * grid-column-end:span calc(<end> - <start> + 1); litehtml previously flowed
 * every item into a single 1fr track, collapsing multi-column text to one
 * word per line. These helpers recover (column, span, row) from the cascade. */
static bool grid_place_int(const tstring& in, int& out)
{
	tstring s = in;
	trim(s);
	if(s.empty())
	{
		return false;
	}
	size_t i = 0;
	bool neg = false;
	if(s[0] == _t('-')) { neg = true; i = 1; }
	else if(s[0] == _t('+')) { i = 1; }
	int v = 0;
	bool any = false;
	for(; i < s.length(); i++)
	{
		if(s[i] < _t('0') || s[i] > _t('9'))
		{
			return false;
		}
		v = v * 10 + (s[i] - _t('0'));
		any = true;
	}
	if(!any)
	{
		return false;
	}
	out = neg ? -v : v;
	return true;
}

/* Additive integer expression, optionally wrapped in calc(): "calc(6 - 2 + 1)". */
static bool grid_place_calc(const tstring& in, int& out)
{
	tstring s = in;
	trim(s);
	if(s.find(_t("calc(")) == 0)
	{
		s = s.substr(5);
		if(!s.empty() && s[s.length() - 1] == _t(')'))
		{
			s = s.substr(0, s.length() - 1);
		}
	}
	int total = 0, sign = 1;
	tstring term;
	bool any = false;
	for(size_t i = 0; i <= s.length(); i++)
	{
		if(i == s.length() || s[i] == _t('+') || s[i] == _t('-'))
		{
			if(!term.empty())
			{
				int v;
				if(!grid_place_int(term, v)) return false;
				total += sign * v;
				any = true;
				term.clear();
			}
			if(i < s.length())
			{
				sign = (s[i] == _t('+')) ? 1 : -1;
			}
		}
		else if(s[i] != _t(' '))
		{
			term += s[i];
		}
	}
	if(!any)
	{
		return false;
	}
	out = total;
	return true;
}

/* Named grid areas (grid-template-areas on the container + grid-area:<name>
 * on an item). GitHub's issue-list rows are display:grid with a
 * grid-template-areas map and place the title via "grid-area:primary"; with
 * only numeric placement understood the title auto-flows into the first
 * min-content track and clips to a couple of glyphs. Rows are the quoted
 * strings of the template; a name's rectangle is the union of the cells that
 * carry it. */
struct grid_area_rect { int row0, row1, col0, col1; };
struct grid_area_entry { tstring name; grid_area_rect r; };
typedef std::vector<grid_area_entry> grid_area_map;

static const grid_area_rect* grid_area_find(const grid_area_map& m, const tstring& name)
{
	for(size_t i = 0; i < m.size(); i++)
		if(m[i].name == name) return &m[i].r;
	return nullptr;
}

static void grid_parse_areas(const tchar_t* spec, grid_area_map& out)
{
	if(!spec) return;
	int row = 0;
	for(const tchar_t* p = spec; *p; )
	{
		if(*p != _t('"') && *p != _t('\'')) { p++; continue; }
		tchar_t q = *p++;
		tstring line;
		while(*p && *p != q) { line += *p; p++; }
		if(*p) p++;
		string_vector names;
		split_string(line, names, _t(" \t"));
		for(size_t i = 0; i < names.size(); i++)
		{
			if(names[i] == _t(".")) continue;
			grid_area_rect* r = const_cast<grid_area_rect*>(grid_area_find(out, names[i]));
			if(!r)
			{
				grid_area_entry e;
				e.name = names[i];
				e.r.row0 = e.r.row1 = row;
				e.r.col0 = e.r.col1 = (int)i;
				out.push_back(e);
			}
			else
			{
				if(row < r->row0) r->row0 = row;
				if(row > r->row1) r->row1 = row;
				if((int)i < r->col0) r->col0 = (int)i;
				if((int)i > r->col1) r->col1 = (int)i;
			}
		}
		row++;
	}
}

static void grid_item_placement(html_tag* el, int n, int& col, int& span, int& row,
		const grid_area_map* areas = nullptr)
{
	col = -1; span = 1; row = -1;
	if(!el)
	{
		return;
	}
	/* A single-ident grid-area that names a template area pins the item to
	 * that rectangle; explicit lines (parsed below) only apply when the
	 * shorthand is numeric or the name is unknown. */
	if(areas && !areas->empty())
	{
		if(const tchar_t* gan = el->get_style_property(_t("grid-area"), false, 0))
		{
			string_vector atk;
			split_string(gan, atk, _t("/"));
			for(size_t i = 0; i < atk.size(); i++) trim(atk[i]);
			if(atk.size() == 1)
			{
				const grid_area_rect* ar = grid_area_find(*areas, atk[0]);
				if(ar)
				{
					row = ar->row0;
					col = ar->col0;
					span = ar->col1 - ar->col0 + 1;
					if(span > n) span = n;
					if(col + span > n) span = n - col;
					if(span < 1) span = 1;
					return;
				}
			}
		}
	}
	tstring start_s, end_s;
	/* grid-area: row-start / col-start / row-end / col-end. apple.com stacks a
	 * card's artwork and its overlay with "grid-area:1/1" on both; without the
	 * shorthand the overlay auto-flows into a second row and the clip hides
	 * it. Explicit lines win over the longhands parsed below. */
	if(const tchar_t* ga = el->get_style_property(_t("grid-area"), false, 0))
	{
		string_vector tk;
		split_string(ga, tk, _t("/"));
		for(size_t i = 0; i < tk.size(); i++) trim(tk[i]);
		if(tk.size() >= 1)
		{
			int rv = 0;
			if(tk[0].find(_t("span")) != 0 && grid_place_calc(tk[0], rv) && rv >= 1) row = rv - 1;
		}
		if(tk.size() >= 2 && tk[1].find(_t("span")) != 0) start_s = tk[1];
		if(tk.size() >= 4 && tk[3].find(_t("span")) != 0) end_s = tk[3];
	}
	const tchar_t* gc = el->get_style_property(_t("grid-column"), false, 0);
	if(gc)
	{
		tstring g = gc;
		size_t slash = g.find(_t('/'));
		if(slash == tstring::npos)
		{
			start_s = g;
		}
		else
		{
			start_s = g.substr(0, slash);
			end_s = g.substr(slash + 1);
		}
	}
	if(const tchar_t* v = el->get_style_property(_t("grid-column-start"), false, 0)) start_s = v;
	if(const tchar_t* v = el->get_style_property(_t("grid-column-end"), false, 0)) end_s = v;

	int sl = 0, eln = 0;
	bool has_start = false, end_is_span = false, has_end_line = false;
	tstring st = start_s; trim(st);
	tstring en = end_s; trim(en);
	if(st.find(_t("span")) == 0)
	{
		int v; if(grid_place_calc(st.substr(4), v) && v > 0) { span = v; }
	}
	else if(grid_place_calc(st, sl))
	{
		if(sl >= 1) { col = sl - 1; has_start = true; }
	}
	if(en.find(_t("span")) == 0)
	{
		int v; if(grid_place_calc(en.substr(4), v) && v > 0) { span = v; end_is_span = true; }
	}
	else if(!en.empty() && grid_place_calc(en, eln))
	{
		has_end_line = true;
	}
	if(has_start)
	{
		if(!end_is_span && has_end_line)
		{
			span = (eln == -1) ? (n - col) : (eln - sl);
		}
		if(span < 1) span = 1;
		if(col + span > n) span = n - col;
	}
	else
	{
		if(span > n) span = n;
	}
	if(const tchar_t* v = el->get_style_property(_t("grid-row-start"), false, 0))
	{
		tstring rs = v; trim(rs);
		int rv;
		if(rs.find(_t("span")) != 0 && grid_place_calc(rs, rv) && rv >= 1)
		{
			row = rv - 1;
		}
	}
}

static int grid_max_content_width(litehtml::html_tag* el, int avail)
{
using namespace litehtml;
int row_gap = 0, col_gap = 0;
flex_parse_gap(el, avail, row_gap, col_gap);
const tchar_t* tc = el->get_style_property(_t("grid-template-columns"), false, 0);
if(!tc) return -1;
std::vector<grid_track> tracks;
grid_parse_tracks(tc, avail, el->get_font_size(), el->get_document(), tracks, col_gap);
int n = (int)tracks.size();
if(n < 2) return -1;
grid_area_map areas;
grid_parse_areas(el->get_style_property(_t("grid-template-areas"), false, 0), areas);

std::vector<element::ptr> items;
for(size_t i = 0; i < el->get_children_count(); i++)
{
element::ptr c = el->get_child((int)i);
if(!participates_in_layout(c)) continue;
element_position ep = c->get_element_position();
if(ep == element_position_absolute || ep == element_position_fixed) continue;
if(c->is_white_space()) continue;
if(c->get_display() == display_contents) continue;
items.push_back(c);
}

/* Same auto-flow cursor as render_grid so items land in the columns the
 * layout pass will actually use. */
std::vector<std::vector<char>> occ;
auto fits = [&](int r, int c, int sp) -> bool {
if(c < 0 || c + sp > n) return false;
if(r >= (int)occ.size()) return true;
for(int cc = c; cc < c + sp; cc++)
if(occ[r][cc]) return false;
return true;
};
auto mark = [&](int r, int c, int sp) {
while((int)occ.size() <= r) occ.push_back(std::vector<char>(n, 0));
for(int cc = c; cc < c + sp; cc++) occ[r][cc] = 1;
};
std::vector<int> colw(n, 0);
int cursor_r = 0, cursor_c = 0;
for(size_t k = 0; k < items.size(); k++)
{
int col = -1, span = 1, row = -1;
if(items[k]->get_display() != display_inline_text)
grid_item_placement(static_cast<html_tag*>(items[k]), n, col, span, row, &areas);
if(span < 1) span = 1;
if(span > n) span = n;
int r;
if(col >= 0)
{
r = (row >= 0) ? row : 0;
while(!fits(r, col, span)) r++;
cursor_r = r;
cursor_c = col + span;
if(cursor_c >= n) cursor_c = 0;
}
else
{
r = cursor_r;
int c = cursor_c;
while(true)
{
if(c + span > n) { r++; c = 0; }
if(fits(r, c, span)) break;
c++;
if(c >= n) { r++; c = 0; }
}
col = c;
cursor_r = r;
cursor_c = c + span;
if(cursor_c >= n) cursor_c = 0;
}
mark(r, col, span);
int iw = preferred_content_width(items[k]) + items[k]->margin_left() + items[k]->margin_right();
if(span == 1)
{
if(iw > colw[col]) colw[col] = iw;
}
else
{
int per = iw / span;
for(int c = col; c < col + span && c < n; c++)
if(per > colw[c]) colw[c] = per;
}
}
int total = 0;
for(int i = 0; i < n; i++)
{
int w = colw[i];
if(tracks[i].is_fixed && tracks[i].fixed_w > w) w = tracks[i].fixed_w;
total += w;
}
total += col_gap * (n - 1);
total += el->padding_left() + el->padding_right() +
 el->border_left() + el->border_right();
return total;
}

int litehtml::html_tag::render_grid( int x, int y, int max_width, bool second_pass /*= false*/ )
{
	int parent_width = max_width;

	calc_outlines(parent_width);

	m_pos.clear();
	m_pos.move_to(x, y);
	m_pos.x += content_margins_left();
	m_pos.y += content_margins_top();

	int ret_width = 0;
	int avail = max_width;
	bool width_auto = true;

	if(!m_css_width.is_predefined())
	{
		/* Resolve a percentage width against the containing block's used
		 * content width (parent_width), not calc_width's recursive walk of
		 * ancestors' specified widths — that walk ignores an ancestor's
		 * max-width clamp and over-measures every percentage descendant
		 * (see the matching fix in html_tag::render_box). */
		int w = (m_css_width.units() == css_units_percentage && !is_body() && have_parent() && parent_width > 0)
			? get_document()->cvt_units(m_css_width, m_font_size, parent_width)
			: calc_width(parent_width);
		if(m_box_sizing == box_sizing_border_box)
		{
			w -= m_padding.width() + m_borders.width();
		}
		ret_width = avail = w;
		width_auto = false;
	}
	else if(avail)
	{
		avail -= content_margins_left() + content_margins_right();
	}
	/* Grid boxes obey max-width just like block and flex boxes. The omission
	 * made Apple's max-width:344px cards expand to the full gallery viewport. */
	if(!m_css_max_width.is_predefined() && !second_pass)
	{
		int mw = get_document()->cvt_units(m_css_max_width, m_font_size, parent_width);
		if(m_box_sizing == box_sizing_border_box)
			mw -= m_padding.left + m_borders.left + m_padding.right + m_borders.right;
		if(avail > mw) avail = mw;
	}
	if(avail < 0) avail = 0;
	std::vector<element::ptr> layout_children;
	collect_box_children(this, layout_children);

	std::vector<grid_track> tracks;
	int row_gap = 0, col_gap = 0;
	flex_parse_gap(this, avail, row_gap, col_gap);
	const tchar_t* tc = get_style_property(_t("grid-template-columns"), false, 0);
	if(tc)
		grid_parse_tracks(tc, avail, m_font_size, get_document(), tracks, col_gap);
	grid_area_map areas;
	grid_parse_areas(get_style_property(_t("grid-template-areas"), false, 0), areas);
	if(tracks.empty())
	{
		/* grid-auto-flow:column with no explicit template: every auto-placed
		 * item opens a NEW implicit column sized by grid-auto-columns, so the
		 * items sit side by side in one row. apple.com's banner-card sections
		 * ("Switch to Mac") are exactly this - two cards in
		 * 'grid-auto-flow:column; grid-auto-columns:minmax(0,1fr)' - and the
		 * single-column fallback below stacked them vertically at full width. */
		const tchar_t* af = get_style_property(_t("grid-auto-flow"), false, 0);
		if(af && t_strstr(af, _t("column")))
		{
			int count = 0;
			for(auto& el : layout_children)
			{
				if(!participates_in_layout(el) || el->is_white_space()) continue;
				element_position ep = el->get_element_position();
				if(ep == element_position_absolute || ep == element_position_fixed) continue;
				count++;
			}
			if(count > 0)
			{
				std::vector<grid_track> proto;
				const tchar_t* ac = get_style_property(_t("grid-auto-columns"), false, 0);
				if(ac)
					grid_parse_tracks(ac, avail, m_font_size, get_document(), proto, col_gap);
				if(proto.empty())
					proto.push_back(grid_track());   /* auto -> 1fr */
				for(int i = 0; i < count; i++)
					tracks.push_back(proto[i % (int)proto.size()]);
			}
		}
	}
	if(tracks.empty())
	{
		/* A grid with no grid-template-columns still gets ONE implicit column,
		 * but only when a child actually places itself: apple.com's gallery
		 * cards are display:grid with no template and stack artwork + overlay
		 * via grid-area:1/1, which block flow pushes below the clip. A template
		 * less grid whose children do NOT place themselves keeps the block
		 * fallback: apple's .tile-ctas gets its two button columns from
		 * ":has(:nth-child(2))", which the selector engine cannot match, and
		 * strict single-column auto-flow would stack the pills vertically. */
		bool placed = false;
		for(auto& el : layout_children)
		{
			if(!participates_in_layout(el) || el->get_display() == display_inline_text) continue;
			if(el->get_style_property(_t("grid-area"), false, 0) ||
			   el->get_style_property(_t("grid-row"), false, 0) ||
			   el->get_style_property(_t("grid-row-start"), false, 0) ||
			   el->get_style_property(_t("grid-column"), false, 0) ||
			   el->get_style_property(_t("grid-column-start"), false, 0))
			{
				placed = true;
				break;
			}
		}
		if(!placed)
			return render_box(x, y, max_width, second_pass);
		grid_track one;
		one.is_fixed = false;
		one.fixed_w = 0;
		one.fr = 1;
		one.is_content = false;
		one.content_min = false;
		tracks.push_back(one);
	}

	int n = (int)tracks.size();
	int gaps = col_gap * (n - 1);
	bool have_content_track = false;
	for(int i = 0; i < n; i++)
		if(tracks[i].is_content) have_content_track = true;

	std::vector<element::ptr> items;
	for(auto& el : layout_children)
	{
		if(!participates_in_layout(el)) continue;
		element_position ep = el->get_element_position();
		if(ep == element_position_absolute || ep == element_position_fixed) continue;
		if(el->is_white_space()) continue;
		switch(el->get_display())
		{
		case display_inline:		el->set_display(display_block);		break;
		case display_inline_block:	el->set_display(display_block);		break;
		case display_inline_flex:	el->set_display(display_flex);		break;
		default:						break;
		}
		items.push_back(el);
	}

	int bottom = 0;

	/* Row tracks. The container's block size decides how they resolve: with
	 * a definite height (or a min-height, per css-grid 12.7.1/12.8 the min is
	 * used as the free space when the height itself is indefinite) fr rows
	 * share the leftover and auto rows stretch into it; otherwise every row
	 * is content-sized. apple.com's "Why Apple" cards are
	 * 'grid-template-rows:auto 1fr; height:100%; min-height:387px' with a
	 * figure{height:100%} in the fr row: content-sizing that row against
	 * the CARD height made the artwork row as tall as the whole card, and
	 * the cards grew to text + card height. */
	int cont_h = -1;
	{
		int bh = 0;
		if(get_predefined_height(bh)) cont_h = border_box_content_height(bh);
		/* A definite height still obeys max-height: bing.com's search form is
		 * "height:100%; max-height:52px" in a full-viewport wrapper, and the
		 * uncapped 844px both stretched the box and fed fr/auto rows a bogus
		 * free-space budget. */
		if(cont_h > 0)
		{
			int mxh = content_box_max_height();
			if(mxh >= 0 && cont_h > mxh) cont_h = mxh;
		}
	}
	int cont_min_h = 0;
	if(!m_css_min_height.is_predefined() && m_css_min_height.units() != css_units_none)
	{
		if(m_css_min_height.units() == css_units_percentage)
		{
			element::ptr p = parent();
			int ph = 0;
			if(p && p->get_predefined_height(ph))
				cont_min_h = m_css_min_height.calc_percent(p->border_box_content_height(ph));
		}
		else
		{
			cont_min_h = get_document()->cvt_units(m_css_min_height, m_font_size, 0);
		}
		if(m_box_sizing == box_sizing_border_box)
			cont_min_h -= m_padding.top + m_padding.bottom + m_borders.top + m_borders.bottom;
		if(cont_min_h < 0) cont_min_h = 0;
	}
	std::vector<grid_track> tmpl_rows, auto_rows;
	int track_avail_h = cont_h > 0 ? cont_h : cont_min_h;
	if(const tchar_t* trs = get_style_property(_t("grid-template-rows"), false, 0))
		grid_parse_tracks(trs, track_avail_h, m_font_size, get_document(), tmpl_rows, row_gap);
	/* grid-auto-rows sizes every implicit row (cycled); minmax(L, ...) floors
	 * it, which is what centers captions inside square member tiles. */
	if(const tchar_t* ar = get_style_property(_t("grid-auto-rows"), false, 0))
		grid_parse_tracks(ar, track_avail_h, m_font_size, get_document(), auto_rows, row_gap);
	auto row_track = [&](int r) -> grid_track {
		if(r < (int)tmpl_rows.size()) return tmpl_rows[r];
		if(!auto_rows.empty()) return auto_rows[(r - (int)tmpl_rows.size()) % (int)auto_rows.size()];
		grid_track t;
		t.is_auto = true;
		return t;
	};
	auto row_is_fr = [](const grid_track& t) -> bool {
		return !t.is_fixed && !t.is_auto && !t.is_content && t.fr > 0;
	};

	/* Author-specified heights, saved so the stretch pass below can force a
	 * row height and a later relayout measures from the clean state again. */
	std::vector<css_length> orig_h(items.size());
	std::vector<css_length> orig_w(items.size());
	std::vector<int> crossv(items.size(), 0);
	for(size_t i = 0; i < items.size(); i++)
	{
		if(items[i]->get_display() != display_inline_text)
		{
			orig_h[i] = static_cast<html_tag*>(items[i])->m_css_height;
			orig_w[i] = static_cast<html_tag*>(items[i])->m_css_width;
		}
	}

	/* Explicit placement: honour grid-column-start/end + span. Google's
	 * Grid_column puts every block on a specific track range; packing items
	 * sequentially into one 1fr track collapsed multi-column text to a word
	 * per line. Items with no explicit column auto-flow into the next free
	 * cell. An occupancy map tracks filled cells so each row can be sized by
	 * its tallest occupant. */
	struct grid_cell { int row; int col; int span; };
	std::vector<grid_cell> place(items.size());
	std::vector<std::vector<char>> occ;	/* occ[row][col] */

	auto fits = [&](int r, int c, int sp) -> bool {
		if(c < 0 || c + sp > n) return false;
		if(r >= (int)occ.size()) return true;
		for(int cc = c; cc < c + sp; cc++)
			if(occ[r][cc]) return false;
		return true;
	};
	auto mark = [&](int r, int c, int sp) {
		while((int)occ.size() <= r) occ.push_back(std::vector<char>(n, 0));
		for(int cc = c; cc < c + sp; cc++) occ[r][cc] = 1;
	};

	int row_count = 0;
	int cursor_r = 0, cursor_c = 0;
	for(size_t k = 0; k < items.size(); k++)
	{
		int col = -1, span = 1, row = -1;
		if(items[k]->get_display() != display_inline_text)
			grid_item_placement(static_cast<html_tag*>(items[k]), n, col, span, row, &areas);
		if(span < 1) span = 1;
		if(span > n) span = n;

		int r;
		if(col >= 0)
		{
			/* An explicit row is taken verbatim: grid items MAY overlap (that
			 * is how grid-area:1/1 stacks a card and its overlay); only auto
			 * placement searches for a free row. */
			if(row >= 0)
			{
				r = row;
			}
			else
			{
				r = 0;
				while(!fits(r, col, span)) r++;
			}
			cursor_r = r;
			cursor_c = col + span;
			if(cursor_c >= n) cursor_c = 0;
		}
		else
		{
			r = cursor_r;
			int c = cursor_c;
			while(true)
			{
				if(c + span > n) { r++; c = 0; }
				if(fits(r, c, span)) break;
				c++;
				if(c >= n) { r++; c = 0; }
			}
			col = c;
			cursor_r = r;
			cursor_c = c + span;
			if(cursor_c >= n) cursor_c = 0;
		}
		mark(r, col, span);
		if(r + 1 > row_count) row_count = r + 1;
		place[k].row = r; place[k].col = col; place[k].span = span;
	}
	if(row_count == 0) row_count = 1;

	/* Track sizing happens AFTER placement: a min-content/max-content track is
	 * sized from the items actually placed in it, so the occupancy map must be
	 * complete first. apple.com's CTA row is
	 * 'grid-template-columns:min-content min-content' - previously the tokens
	 * fell through to fr=1 and the two pills each got half the container. */
	int fixed_sum = 0, content_sum = 0;
	float fr_sum = 0;
	for(int i = 0; i < n; i++)
	{
		if(tracks[i].is_fixed) fixed_sum += tracks[i].fixed_w;
		else if(tracks[i].is_content) content_sum += 0;	/* measured below */
		else fr_sum += tracks[i].fr;
	}
	std::vector<int> col_w(n, 0);
	for(int i = 0; i < n; i++)
		if(tracks[i].is_fixed) col_w[i] = tracks[i].fixed_w;
	if(have_content_track)
	{
		for(int i = 0; i < n; i++)
		{
			if(!tracks[i].is_content) continue;
			int w = 0;
			for(size_t k = 0; k < items.size(); k++)
			{
				if(place[k].col != i || place[k].span != 1) continue;
				element::ptr el = items[k];
				int iw = 0;
				if(el->get_display() == display_inline_text)
				{
					litehtml::size sz;
					el->get_content_size(sz, avail);
					iw = sz.width;
				}
				else
				{
					/* Measuring at the full available width lets a wrapping
					 * item lay out once instead of iteratively growing the
					 * track; the preferred width is then read back from the
					 * children (positions ignored, see preferred_content_width).
					 * With white-space:nowrap (apple's .button) the laid-out
					 * width already IS the max-content width. */
					static_cast<html_tag*>(el)->m_css_height = orig_h[k];
					static_cast<html_tag*>(el)->m_css_width = orig_w[k];
					el->render(0, 0, avail, second_pass);
					iw = tracks[i].content_min ? grid_min_content_contrib(el)
												: preferred_content_width(el);
					/* A block item rendered at `avail` fills it (m_pos.width ==
					 * avail), so clamping max-content up to the laid-out width
					 * inflates the track to the whole grid and starves every fr
					 * track (GitHub's issue rows: the max-content metadata track
					 * ate the full 874px and the 1fr title track got 0). Only a
					 * box that shrank to fit (laid-out width below avail) carries
					 * a real max-content in m_pos.width. */
					if(iw < (int)el->get_position().width &&
					   (int)el->get_position().width < avail && !tracks[i].content_min)
						iw = (int)el->get_position().width;
				}
				iw += el->margin_left() + el->margin_right();
				if(iw > w) w = iw;
			}
			/* Items spanning several tracks distribute their contribution over
			 * the spanned content tracks (rare; keeps the tracks from
			 * collapsing to zero under a spanning item). */
			for(size_t k = 0; k < items.size(); k++)
			{
				if(place[k].span < 2) continue;
				if(i < place[k].col || i >= place[k].col + place[k].span) continue;
				int outer = 0, ctracks = 0;
				for(int c = place[k].col; c < place[k].col + place[k].span && c < n; c++)
				{
					if(c + 1 < place[k].col + place[k].span) outer += col_gap;
					if(tracks[c].is_content) ctracks++;
				}
				if(ctracks == 0) continue;
				element::ptr el = items[k];
				int iw = 0;
				if(el->get_display() != display_inline_text)
				{
					el->render(0, 0, avail, second_pass);
					iw = tracks[i].content_min ? grid_min_content_contrib(el)
												: preferred_content_width(el);
				}
				iw += el->margin_left() + el->margin_right() - outer;
				if(iw < 0) iw = 0;
				iw /= ctracks;
				if(iw > w) w = iw;
			}
			col_w[i] = w;
			content_sum += w;
		}
	}
	int flex_avail = avail - gaps - fixed_sum - content_sum;
	if(flex_avail < 0) flex_avail = 0;
	for(int i = 0; i < n; i++)
	{
		if(tracks[i].is_fixed || tracks[i].is_content) continue;
		int share = fr_sum > 0 ? (int)((float)flex_avail * tracks[i].fr / fr_sum) : 0;
		/* css-grid 12.7.1: a flexible track's base size is floored at its min
		 * (minmax(30%,1fr) keeps 30% even when the non-flexible tracks - an
		 * over-measured max-content metadata column on GitHub's issue rows -
		 * eat the whole free space). Without the floor the fr share went to 0
		 * and the title column collapsed to nothing. */
		if(tracks[i].min_w > share) share = tracks[i].min_w;
		col_w[i] = share;
	}

	/* justify-content shifts/grows the whole track group inside the container:
	 * apple.com centres its CTA pills with 'justify-content:center'. Without
	 * this the track group always hugged the inline-start edge. */
	int lead = 0, jgap = 0;
	int used = content_sum + fixed_sum + gaps;
	for(int i = 0; i < n; i++)
		if(!tracks[i].is_fixed && !tracks[i].is_content) used += col_w[i];
	int leftover = avail - used;
	if(leftover > 0)
	{
		const tchar_t* jc = get_style_property(_t("justify-content"), false, 0);
		if(jc)
		{
			tstring j = jc;
			trim(j);
			if(j == _t("center")) lead = leftover / 2;
			else if(j == _t("flex-end") || j == _t("end") || j == _t("right")) lead = leftover;
			else if(j == _t("space-between") && n > 1) jgap = leftover / (n - 1);
			else if(j == _t("space-around")) { jgap = leftover / n; lead = jgap / 2; }
			else if(j == _t("space-evenly")) { jgap = leftover / (n + 1); lead = jgap; }
		}
	}
	std::vector<int> col_xpos(n, 0);
	{
		int ix = lead;
		for(int i = 0; i < n; i++)
		{
			col_xpos[i] = ix;
			ix += col_w[i] + col_gap + jgap;
		}
	}

	auto col_x = [&](int col) -> int {
		return col_xpos[col];
	};
	auto col_span_w = [&](int col, int span) -> int {
		int w = 0;
		for(int c = col; c < col + span && c < n; c++)
		{
			w += col_w[c];
			if(c + 1 < col + span) w += col_gap;
		}
		return w;
	};

	/* Form controls report is_replaced(), so litehtml sizes them to their
	 * intrinsic width and they left-align inside the cell, leaving the rest
	 * empty (a two-button .segmented control showed each button at ~76px in a
	 * ~128px 1fr track). Real browsers blockify grid items and, with the
	 * default justify-self:stretch, fill the cell. Mirror that for auto-width
	 * form widgets by pinning the CSS width to the cell box for this render. */
	auto stretch_item_width = [&](const element::ptr& el, int outer) {
		if(el->eweb_form_widget() == 0) return;
		html_tag* t = static_cast<html_tag*>(el);
		if(!t->m_css_width.is_predefined()) return;
		int w = outer - el->margin_left() - el->margin_right();
		if(w < 0) w = 0;
		css_length cw;
		cw = (float)w;
		t->m_css_width = cw;
	};

	/* Phase 1 - measure. Every item is laid out once at its cell width to get
	 * its natural outer height. A percentage height is measured as 'auto':
	 * it resolves against the grid AREA, whose size is not known until the
	 * row is sized (resolving it against the container here is exactly the
	 * bug described above). Fixed rows skip the measurement - the track is
	 * definite regardless of content. */
	std::vector<grid_track> rtr(row_count);
	std::vector<int> row_nat(row_count, 0);
	for(int r = 0; r < row_count; r++) rtr[r] = row_track(r);

	auto item_is_pct_h = [&](size_t k) -> bool {
		return !orig_h[k].is_predefined() && orig_h[k].units() == css_units_percentage;
	};
	for(size_t k = 0; k < items.size(); k++)
	{
		int r = place[k].row;
		element::ptr el = items[k];
		if(rtr[r].is_fixed && el->get_display() != display_inline_text) continue;
		int ix = col_x(place[k].col);
		int outer = col_span_w(place[k].col, place[k].span);
		int cross = 0;
		if(el->get_display() == display_inline_text)
		{
			litehtml::size sz;
			el->get_content_size(sz, outer);
			el->m_pos = sz;
			el->m_pos.x = ix;
			el->m_pos.y = 0;
			cross = sz.height;
		}
		else
		{
			html_tag* git = static_cast<html_tag*>(el);
			git->m_css_height = orig_h[k];
			if(item_is_pct_h(k)) git->m_css_height.predef(0);
			git->m_css_width = orig_w[k];
			stretch_item_width(el, outer);
			el->render(ix, 0, outer, second_pass);
			/* A row track is sized by the item's OUTER box. Measuring the
			 * content height alone dropped each tile's vertical padding -
			 * apple.com's .section grids (gap:12px, one tile per row,
			 * .tile-wrapper padding up to 69px) then stacked every row inside
			 * the previous tile, overlapping the whole page top to bottom. */
			cross = el->get_position().height + el->padding_top() + el->padding_bottom()
				+ el->border_top() + el->border_bottom()
				+ el->margin_top() + el->margin_bottom();
		}
		crossv[k] = cross;
		if(cross > row_nat[r]) row_nat[r] = cross;
	}

	/* Phase 2 - size the row tracks. */
	std::vector<int> row_h(row_count, 0);
	int rows_used = row_gap * (row_count - 1);
	bool have_fr_row = false, have_auto_row = false;
	for(int r = 0; r < row_count; r++)
	{
		if(rtr[r].is_fixed)
			row_h[r] = rtr[r].fixed_w;
		else
			row_h[r] = row_nat[r] > rtr[r].min_w ? row_nat[r] : rtr[r].min_w;
		if(row_is_fr(rtr[r])) have_fr_row = true;
		else if(rtr[r].is_auto) have_auto_row = true;
		rows_used += row_h[r];
	}
	int target_h = cont_h > cont_min_h ? cont_h : cont_min_h;
	if(target_h > rows_used)
	{
		if(have_fr_row)
		{
			/* css-grid 12.7.1: hypothetical fr = free / sum(fr); a flexible
			 * track whose base (content) size already exceeds its share is
			 * frozen at that size and the rest re-shared. */
			std::vector<char> flex(row_count, 0);
			int inflex = row_gap * (row_count - 1);
			for(int r = 0; r < row_count; r++)
			{
				if(row_is_fr(rtr[r])) flex[r] = 1;
				else inflex += row_h[r];
			}
			for(;;)
			{
				float fsum = 0;
				for(int r = 0; r < row_count; r++) if(flex[r]) fsum += rtr[r].fr;
				if(fsum <= 0) break;
				int space = target_h - inflex;
				if(space < 0) space = 0;
				bool frozen = false;
				for(int r = 0; r < row_count; r++)
				{
					if(!flex[r]) continue;
					int share = (int)((float)space * rtr[r].fr / fsum);
					if(row_h[r] > share)
					{
						flex[r] = 0;
						inflex += row_h[r];
						frozen = true;
					}
				}
				if(frozen) continue;
				for(int r = 0; r < row_count; r++)
					if(flex[r]) row_h[r] = (int)((float)space * rtr[r].fr / fsum);
				break;
			}
		}
		else if(have_auto_row)
		{
			/* 12.8 stretch auto tracks (align-content:normal): the leftover is
			 * split equally between the auto rows. */
			const tchar_t* ac = get_style_property(_t("align-content"), false, 0);
			bool stretch = true;
			if(ac)
			{
				tstring a = ac; trim(a);
				stretch = (a == _t("stretch") || a == _t("normal"));
			}
			if(stretch)
			{
				int cnt = 0;
				for(int r = 0; r < row_count; r++) if(rtr[r].is_auto && !rtr[r].is_fixed) cnt++;
				int extra = (target_h - rows_used) / cnt;
				for(int r = 0; r < row_count; r++) if(rtr[r].is_auto && !rtr[r].is_fixed) row_h[r] += extra;
			}
		}
	}

	/* Phase 3 - place. Items are re-laid out only when the row changed their
	 * size (stretch, percentage height, fixed track); otherwise the measured
	 * box is just moved into the row - a grid item is a floats holder and its
	 * children are positioned relative to it, so the subtree follows. */
	for(int r = 0; r < row_count; r++)
	{
		for(size_t k = 0; k < items.size(); k++)
		{
			if(place[k].row != r) continue;
			element::ptr el = items[k];
			if(el->get_display() == display_inline_text)
			{
				el->m_pos.y = bottom;
				continue;
			}
			int ix = col_x(place[k].col);
			int outer = col_span_w(place[k].col, place[k].span);
			html_tag* gst = static_cast<html_tag*>(el);
			bool pct = item_is_pct_h(k);
			if(!pct && !rtr[r].is_fixed && crossv[k] >= row_h[r])
			{
				el->m_pos.x = ix + el->content_margins_left();
				el->m_pos.y = bottom + el->content_margins_top();
				continue;
			}
			/* Fixed-height items keep their height and sit at the row start
			 * (align-self:stretch only applies to auto heights). */
			if(!pct && !orig_h[k].is_predefined())
			{
				if(rtr[r].is_fixed)
				{
					gst->m_css_height = orig_h[k];
					gst->m_css_width = orig_w[k];
					stretch_item_width(el, outer);
					el->render(ix, bottom, outer, second_pass);
				}
				else
				{
					el->m_pos.x = ix + el->content_margins_left();
					el->m_pos.y = bottom + el->content_margins_top();
				}
				continue;
			}
			/* Percentage heights resolve against the grid area (= the row);
			 * auto heights stretch to it. The forced height is interpreted per
			 * the item's box-sizing: a border-box item keeps its padding inside
			 * the row, a content-box item outside it - one raw value made
			 * stretched tiles either fall short of the row or overflow it by
			 * their padding. */
			int inner = pct ? orig_h[k].calc_percent(row_h[r])
							: row_h[r] - el->margin_top() - el->margin_bottom();
			if(gst->m_box_sizing == box_sizing_border_box || !pct)
				inner -= el->padding_top() + el->padding_bottom() + el->border_top() + el->border_bottom();
			if(inner < 0) inner = 0;
			css_length h;
			h = (float)inner;
			gst->m_css_height = h;
			gst->m_css_width = orig_w[k];
			stretch_item_width(el, outer);
			el->render(ix, bottom, outer, second_pass);
		}

		bottom += row_h[r];
		if(r + 1 < row_count) bottom += row_gap;
	}

	/* Drop the forced row heights again: m_pos already carries the stretched
	 * boxes, and the next relayout must measure the author's heights. */
	for(size_t k = 0; k < items.size(); k++)
	{
		if(items[k]->get_display() != display_inline_text)
		{
			static_cast<html_tag*>(items[k])->m_css_height = orig_h[k];
			static_cast<html_tag*>(items[k])->m_css_width = orig_w[k];
		}
	}

	m_pos.width = width_auto ? avail : avail;
	/* A definite height is the box height (content overflows, it does not
	 * grow the box); min-height floors an auto one. */
	m_pos.height = cont_h >= 0 ? cont_h : bottom;
	/* Cap before the min floor: on a min>max conflict the min wins. */
	{
		int mxh = content_box_max_height();
		if(mxh >= 0 && m_pos.height > mxh) m_pos.height = mxh;
	}
	if(cont_h < 0 && cont_min_h > m_pos.height) m_pos.height = cont_min_h;
	calc_auto_margins(parent_width);

	m_pos.move_to(x, y);
	m_pos.x += content_margins_left();
	m_pos.y += content_margins_top();

	ret_width = avail + content_margins_left() + content_margins_right();
	return ret_width;
}
