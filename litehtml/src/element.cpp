#include "html.h"
#include "element.h"
#include "document.h"
#include "html_tag.h"	/* [CDSK] diagnostic: html_tag::children() walk */

#define LITEHTML_EMPTY_FUNC			{}
#define LITEHTML_RETURN_FUNC(ret)	{return ret;}

litehtml::element::element(litehtml::document* doc) : m_doc(doc), m_parent(nullptr)
{
	m_box		= 0;
	m_skip		= false;
	m_has_pospart	= false;
	m_has_floater	= false;
	m_step_stamp	= 0;
	m_step_done		= false;
	m_sheets_applied = false;
	m_el_magic		= (unsigned int)ELEMENT_LIVE_MAGIC;
}

litehtml::element::~element()
{
	/* Clear the liveness tag first so a JS wrapper still holding this handle is
	 * rejected by element::is_live_handle() the instant the node dies. */
	m_el_magic		= 0;
}


bool litehtml::element::is_point_inside( int x, int y )
{
	if(get_display() != display_inline && get_display() != display_table_row)
	{
		position pos = m_pos;
		pos += m_padding;
		pos += m_borders;
		if(pos.is_point_inside(x, y))
		{
			return true;
		} else
		{
			return false;
		}
	} else
	{
		position::vector boxes;
		get_inline_boxes(boxes);
		for(position::vector::iterator box = boxes.begin(); box != boxes.end(); box++)
		{
			if(box->is_point_inside(x, y))
			{
				return true;
			}
		}
	}
	return false;
}

/* Paint-time var() fallback. A runtime re-cascade can re-add a raw
 * var(--token) declaration to m_style after the node was last parsed (the
 * re-parse that would expand it has not reached the node), and
 * web_color::from_string maps such a leftover to alpha 0 - the text paints
 * invisible (Pinterest's Gestalt hero/button labels). The token is still
 * resolvable: each html_tag's m_custom_props is the inherited+own merged map
 * populated by resolve_custom_properties, so the nearest non-null map up the
 * chain holds every custom property visible here. Token values may themselves
 * reference other tokens (a --comp-* aliasing a --sema-* aliasing a --base-*),
 * so expand recursively. Returns false when a referenced name is undefined and
 * carries no fallback. Hot path: get_color gates on a "var(" substring test, so
 * already-resolved values never reach this. */
static bool eweb_expand_var_chain(const litehtml::element* el, const litehtml::tstring& in, litehtml::tstring& out, int depth)
{
	if(depth > 8)
		return false;
	out.clear();
	size_t i = 0;
	while(i < in.length())
	{
		size_t f = in.find(_t("var("), i);
		if(f == litehtml::tstring::npos)
		{
			out += in.substr(i);
			break;
		}
		out += in.substr(i, f - i);
		int paren = 1;
		size_t j = f + 4;
		size_t comma = litehtml::tstring::npos;
		while(j < in.length() && paren > 0)
		{
			litehtml::tchar_t c = in[j];
			if(c == _t('(')) paren++;
			else if(c == _t(')')) { paren--; if(paren == 0) break; }
			else if(c == _t(',') && paren == 1 && comma == litehtml::tstring::npos) comma = j;
			j++;
		}
		if(j >= in.length())
			return false;
		litehtml::tstring name = in.substr(f + 4, (comma == litehtml::tstring::npos ? j : comma) - (f + 4));
		while(!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
		while(!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
		litehtml::tstring sub;
		bool found = false;
		for(const litehtml::element* p = el; p != nullptr && !found; p = p->parent())
		{
			const litehtml::string_map* cp = p->get_custom_props();
			if(cp == nullptr) continue;
			litehtml::string_map::const_iterator it = cp->find(name);
			if(it != cp->end()) { sub = it->second; found = true; }
		}
		if(!found)
		{
			if(comma == litehtml::tstring::npos)
				return false;
			sub = in.substr(comma + 1, j - comma - 1);
			while(!sub.empty() && (sub.front() == ' ' || sub.front() == '\t')) sub.erase(sub.begin());
			while(!sub.empty() && (sub.back() == ' ' || sub.back() == '\t')) sub.pop_back();
		}
		if(sub.find(_t("var(")) != litehtml::tstring::npos)
		{
			litehtml::tstring sub2;
			if(!eweb_expand_var_chain(el, sub, sub2, depth + 1))
				return false;
			sub = sub2;
		}
		out += sub;
		i = j + 1;
	}
	return true;
}

litehtml::web_color litehtml::element::get_color( const tchar_t* prop_name, bool inherited, const litehtml::web_color& def_color )
{
	const tchar_t* clrstr = get_style_property(prop_name, inherited, 0);
	if(!clrstr)
	{
		return def_color;
	}
	/* CSS-wide keywords have spec-defined computed values, but
	 * web_color::from_string maps any unrecognised token (them included) to
	 * alpha 0, the invalid-colour fallback. The UA sheet dresses form controls
	 * in `color: initial`, which turned every glyph inside a container-mode
	 * <button> transparent. Resolve the keywords here instead: the initial
	 * value of `color` is canvastext black, background-color's is transparent,
	 * border/outline-color's is currentColor; `inherit` and `unset` on the
	 * inherited `color` property take the parent's computed value. */
	if(!t_strcasecmp(clrstr, _t("initial")) || !t_strcasecmp(clrstr, _t("inherit")) ||
	   !t_strcasecmp(clrstr, _t("unset")))
	{
		bool want_parent = !t_strcasecmp(clrstr, _t("inherit")) ||
			(!t_strcasecmp(clrstr, _t("unset")) && !t_strcmp(prop_name, _t("color")));
		if(want_parent)
		{
			element::ptr p = parent();
			if(p)
			{
				return p->get_color(prop_name, true, def_color);
			}
			return def_color;
		}
		if(!t_strcmp(prop_name, _t("color")))
		{
			return web_color(0, 0, 0, 255);
		}
		if(!t_strcmp(prop_name, _t("background-color")))
		{
			return web_color(0, 0, 0, 0);
		}
		return get_color(_t("color"), true, def_color);
	}
	/* A raw var(--token) that survived the cascade (a runtime re-cascade re-added
	 * the declaration but the re-parse has not reached this node) maps to alpha 0
	 * in from_string, so the text paints invisible. Resolve it against the
	 * element's custom-property chain first; the merged map still holds the token
	 * even when m_style's expanded copy was rebuilt raw (see eweb_expand_var_chain).
	 * Gated on a "var(" substring so resolved values skip this entirely. */
	litehtml::tstring resolved_var;
	const tchar_t* raw_clrstr = clrstr;
	if(t_strstr(clrstr, _t("var(")) != nullptr &&
	   eweb_expand_var_chain(this, clrstr, resolved_var, 0))
	{
		clrstr = resolved_var.c_str();
	}
	litehtml::web_color rc = web_color::from_string(clrstr, get_document()->container());
	/* TEMP DIAGNOSTIC (EWEB_COLDBG): reveal a raw-var text colour and whether the
	 * paint-time fallback resolved it (Pinterest hero text painted invisible). */
	static int s_coldbg = -1;
	if(s_coldbg < 0) s_coldbg = (getenv("EWEB_COLDBG") != NULL) ? 1 : 0;
	if(s_coldbg && !t_strcmp(prop_name, _t("color")) &&
	   t_strstr(raw_clrstr, _t("var(")) != nullptr) {
		static int s_coldbg_n = 0;
		if(s_coldbg_n < 40) {
			s_coldbg_n++;
			const tchar_t* cls = get_attr(_t("class"));
			fprintf(stderr, "[COLDBG] var color \"%s\" -> \"%s\" a=%d el=<%s class=\"%s\">\n",
				raw_clrstr, clrstr, (int)rc.alpha, get_tagName() ? get_tagName() : "?",
				cls ? cls : "");
		}
	}
	return rc;
}

/* Resolve a colour VALUE obtained from an own-property fetch (the
 * background-color and border-*-color parse sites keep their own fetch so
 * animation overrides still win). The currentcolor keyword computes to the
 * element's own computed `color`, but web_color::from_string maps any
 * unrecognised token - it included - to alpha 0, which silently dropped
 * every `background-color: currentcolor` paint (MDN's mask-image icon glyphs
 * and nav icon boxes are solid currentcolor colours shaped by a mask). */
litehtml::web_color litehtml::element::resolve_color_value( const tchar_t* val, const litehtml::web_color& def_color )
{
	if(!val)
	{
		return def_color;
	}
	if(!t_strcasecmp(val, _t("currentcolor")))
	{
		return get_color(_t("color"), true, def_color);
	}
	return web_color::from_string(val, get_document()->container());
}

litehtml::position litehtml::element::get_placement() const
{
	litehtml::position pos = m_pos;
	element::ptr cur_el = parent();
	while(cur_el)
	{
		pos.x += cur_el->m_pos.x;
		pos.y += cur_el->m_pos.y;
		/* An overflow:auto/scroll ancestor paints this subtree shifted by its
		 * scroll offset, so the RENDERED absolute position subtracts it. This
		 * keeps getBoundingClientRect, the draw cull band and every placement
		 * consumer aligned with what is actually on screen. offsetTop uses
		 * get_placement_layout() instead (layout position, scroll-blind). */
		int sx = 0, sy = 0;
		cur_el->eweb_get_scroll(&sx, &sy);
		pos.x -= sx;
		pos.y -= sy;
		cur_el = cur_el->parent();
	}
	return pos;
}

litehtml::position litehtml::element::get_placement_layout() const
{
	litehtml::position pos = m_pos;
	element::ptr cur_el = parent();
	while(cur_el)
	{
		pos.x += cur_el->m_pos.x;
		pos.y += cur_el->m_pos.y;
		cur_el = cur_el->parent();
	}
	return pos;
}

void litehtml::element::eweb_scroll_extent(int* w, int* h) const
{
	if(w) *w = m_pos.width;
	if(h) *h = m_pos.height;
}

bool litehtml::element::get_caret_rect(int offset, position& rect)
{
	/* Fallback: the element's own content box left edge (an empty host's
	 * caret sits at its start). Text nodes and containers override. */
	(void)offset;
	rect = get_placement_layout();
	rect.width = 0;
	return true;
}

void litehtml::element::eweb_clamp_scroll_tree()
{
	for(size_t i = 0; i < get_children_count(); i++)
	{
		element::ptr ch = get_child((int)i);
		if(ch) ch->eweb_clamp_scroll_tree();
	}
}

bool litehtml::element::is_inline_box() const
{
	style_display d = get_display();
	if(	d == display_inline || 
		d == display_inline_block || 
		d == display_inline_text ||
		d == display_inline_flex ||
		 d == display_inline_grid)
	{
		return true;
	}
	return false;
}

bool litehtml::element::collapse_top_margin() const
{
	if(!m_borders.top && !m_padding.top && in_normal_flow() && get_float() == float_none && m_margins.top >= 0 && have_parent())
	{
		return true;
	}
	return false;
}

bool litehtml::element::collapse_bottom_margin() const
{
	if(!m_borders.bottom && !m_padding.bottom && in_normal_flow() && get_float() == float_none && m_margins.bottom >= 0 && have_parent())
	{
		return true;
	}
	return false;
}

bool litehtml::element::get_predefined_height(int& p_height) const
{
	css_length h = get_css_height();
	if(h.is_predefined())
	{
		p_height = m_pos.height;
		return false;
	}
	if(h.units() == css_units_percentage)
	{
		element::ptr el_parent = parent();
		if (!el_parent)
		{
			position client_pos;
			get_document()->container()->get_client_rect(client_pos);
			p_height = h.calc_percent(client_pos.height);
			return true;
		} else
		{
			int ph = 0;
			if (el_parent->get_predefined_height(ph))
			{
				/* percentages resolve against the parent's CONTENT box */
				p_height = h.calc_percent(el_parent->border_box_content_height(ph));
				if (is_body())
				{
					p_height -= content_margins_height();
				}
				return true;
			} else
			{
				p_height = m_pos.height;
				return false;
			}
		}
	}
	p_height = get_document()->cvt_units(h, get_font_size());
	return true;
}

void litehtml::element::calc_document_size( litehtml::size& sz, int x /*= 0*/, int y /*= 0*/ )
{
	if(is_visible())
	{
		/* EWEB_DOCID diagnostic: log the ACCUMULATED contributors that push the
		 * document width past the 1280 viewport (window 1284..1500 catches the
		 * observed 1350). The draw-side [WIDE] walker only sees parent-relative
		 * boxes, so it cannot identify who sets sz.width. */
		if(getenv("EWEB_DOCID") != nullptr)
		{
			int val = x + right();
			if(val > 1284 && val < 1500)
			{
				static int s_cdsBudget = 400;
				if(s_cdsBudget > 0)
				{
					s_cdsBudget--;
					const char* cdstag = get_tagName();
					const char* cdscls = get_attr("class");
					fprintf(stderr, "[CDS] val=%d x=%d right=%d tag=%s cls=%s\n",
							val, x, right(),
							(cdstag != nullptr) ? cdstag : "",
							(cdscls != nullptr) ? cdscls : "");
					/* parent chain (6 levels up) to identify WHICH box_k this is */
					element* cdsp = parent();
					for(int up = 0; up < 6 && cdsp != nullptr; up++)
					{
						const char* ptag = cdsp->get_tagName();
						const char* pcls = cdsp->get_attr("class");
						const position& pp = cdsp->get_position();
						fprintf(stderr, "[CDSP] up%d tag=%s cls=%s w=%d\n", up,
								(ptag != nullptr) ? ptag : "",
								(pcls != nullptr) ? pcls : "", pp.width);
						cdsp = cdsp->parent();
					}
					/* one-level child dump of the near-max contributor (the
					 * 1350 footer box_k): which inner column refuses to shrink
					 * or wrap. Element base has no children(); div/tag elements
					 * are html_tag in litehtml (text nodes have empty tag). */
					if(val >= 1340 && cdstag != nullptr && cdstag[0] != 0 && cdstag[0] != ':')
					{
						/* culprit's OWN computed style: children are only 980
						 * wide, so 1350 comes from this box's sizing, not from
						 * content min-content. */
						const tchar_t* cw = get_style_property(_t("width"), false); const tchar_t* cbs = get_style_property(_t("box-sizing"), false);
						const tchar_t* cminw = get_style_property(_t("min-width"), false);
						const tchar_t* cmaxw = get_style_property(_t("max-width"), false);
						const tchar_t* cgrow = get_style_property(_t("flex-grow"), false);
						const tchar_t* cbasis = get_style_property(_t("flex-basis"), false);
						const tchar_t* cpl = get_style_property(_t("padding-left"), false);
						const tchar_t* cpr = get_style_property(_t("padding-right"), false);
						fprintf(stderr, "[CDSW] bs=%s width=%s min=%s max=%s grow=%s basis=%s pl=%s pr=%s\n",
								cbs ? cbs : _t("-"), cw ? cw : _t("-"), cminw ? cminw : _t("-"), cmaxw ? cmaxw : _t("-"),
								cgrow ? cgrow : _t("-"), cbasis ? cbasis : _t("-"),
								cpl ? cpl : _t("-"), cpr ? cpr : _t("-"));
						/* resolved box values: decompose the bogus 1350
						 * (980 content + 300 padding + 70 ? = 1350). */
						const position& selfp = get_placement();
						fprintf(stderr, "[CDSV] mx=%d mw=%d padL=%d padR=%d borL=%d borR=%d marL=%d marR=%d\n",
								selfp.x, selfp.width, padding_left(), padding_right(),
								border_left(), border_right(),
								content_margins_left(), content_margins_right());
						html_tag* cdsself = static_cast<html_tag*>(this);
						int cn = 0;
						for(auto& cdsch : cdsself->children())
						{
							if(cn >= 14) break;
							const char* ctag = cdsch->get_tagName();
							const char* ccls = cdsch->get_attr("class");
							const position& cp = cdsch->get_position();
							fprintf(stderr, "[CDSK] ch%d tag=%s cls=%s x=%d w=%d\n",
									cn, (ctag != nullptr) ? ctag : "",
									(ccls != nullptr) ? ccls : "", cp.x, cp.width);
							cn++;
						}
					}
				}
			}
		}
		sz.width	= std::max(sz.width,	x + right());
		sz.height	= std::max(sz.height,	y + bottom());
	}
}

void litehtml::element::get_redraw_box(litehtml::position& pos, int x /*= 0*/, int y /*= 0*/)
{
	if(is_visible())
	{
		int p_left		= std::min(pos.left(),	x + m_pos.left() - m_padding.left - m_borders.left);
		int p_right		= std::max(pos.right(), x + m_pos.right() + m_padding.left + m_borders.left);
		int p_top		= std::min(pos.top(), y + m_pos.top() - m_padding.top - m_borders.top);
		int p_bottom	= std::max(pos.bottom(), y + m_pos.bottom() + m_padding.bottom + m_borders.bottom);

		pos.x = p_left;
		pos.y = p_top;
		pos.width	= p_right - p_left;
		pos.height	= p_bottom - p_top;
	}
}

int litehtml::element::calc_width(int defVal) const
{
	css_length w = get_css_width();
	if(w.is_predefined())
	{
		return defVal;
	}
	if(w.units() == css_units_percentage)
	{
		element::ptr el_parent = parent();
		if (!el_parent)
		{
			position client_pos;
			get_document()->container()->get_client_rect(client_pos);
			return w.calc_percent(client_pos.width);
		} else
		{
			int pw = el_parent->calc_width(defVal);
			if (is_body())
			{
				pw -= content_margins_width();
			}
			return w.calc_percent(pw);
		}
	}
	return 	get_document()->cvt_units(w, get_font_size());
}

bool litehtml::element::is_ancestor(const ptr &el) const
{
	element::ptr el_parent = parent();
	while(el_parent && el_parent != el)
	{
		el_parent = el_parent->parent();
	}
	if(el_parent)
	{
		return true;
	}
	return false;
}

int litehtml::element::get_inline_shift_left()
{
	int ret = 0;
	element::ptr el_parent = parent();
	if (el_parent)
	{
		if (el_parent->get_display() == display_inline)
		{
			style_display disp = get_display();

			if (disp == display_inline_text || disp == display_inline_block || disp == display_inline)
			{
				element::ptr el = this;
				while (el_parent && el_parent->get_display() == display_inline)
				{
					if (el_parent->is_first_child_inline(el))
					{
						ret += el_parent->padding_left() + el_parent->border_left() + el_parent->margin_left();
					}
					else
					{
						/* This node is NOT the first inline child of el_parent, so
						 * it does not sit at el_parent's left content edge. By CSS
						 * an inline box's left padding only offsets the very
						 * first inline content on the line; any preceding sibling
						 * already consumed it. Stop the ascent: no outer ancestor's
						 * left padding may apply either. Without this break a nested
						 * inline (e.g. <span style="padding:0 1em"><a>Contact
						 * us</a></span>) leaked the outer padding onto EVERY word -
						 * "us" is not a's first child, yet a IS span's first child,
						 * so the old walk kept going and stretched the inter-word
						 * space by 1em. */
						break;
					}
					el = el_parent;
					el_parent = el_parent->parent();
				}
			}
		}
	}

	return ret;
}

int litehtml::element::get_inline_shift_right()
{
	int ret = 0;
	element::ptr el_parent = parent();
	if (el_parent)
	{
		if (el_parent->get_display() == display_inline)
		{
			style_display disp = get_display();

			if (disp == display_inline_text || disp == display_inline_block || disp == display_inline)
			{
				element::ptr el = this;
				while (el_parent && el_parent->get_display() == display_inline)
				{
					if (el_parent->is_last_child_inline(el))
					{
						ret += el_parent->padding_right() + el_parent->border_right() + el_parent->margin_right();
					}
					else
					{
						/* Mirror of get_inline_shift_left: not the last inline child
						 * => not at el_parent's right content edge, so no outer
						 * ancestor's right padding applies. Stop the ascent. */
						break;
					}
					el = el_parent;
					el_parent = el_parent->parent();
				}
			}
		}
	}

	return ret;
}

void litehtml::element::apply_relative_shift(int parent_width)
{
	css_offsets offsets;
	if (get_element_position(&offsets) == element_position_relative)
	{
		element::ptr parent_ptr = parent();
		if (!offsets.left.is_predefined())
		{
			m_pos.x += offsets.left.calc_percent(parent_width);
		}
		else if (!offsets.right.is_predefined())
		{
			m_pos.x -= offsets.right.calc_percent(parent_width);
		}
		if (!offsets.top.is_predefined())
		{
			int h = 0;

			if (offsets.top.units() == css_units_percentage)
			{
				element::ptr el_parent = parent();
				if (el_parent)
				{
					el_parent->get_predefined_height(h);
				}
			}

			m_pos.y += offsets.top.calc_percent(h);
		}
		else if (!offsets.bottom.is_predefined())
		{
			int h = 0;

			if (offsets.top.units() == css_units_percentage)
			{
				element::ptr el_parent = parent();
				if (el_parent)
				{
					el_parent->get_predefined_height(h);
				}
			}

			m_pos.y -= offsets.bottom.calc_percent(h);
		}
	}
}

void litehtml::element::calc_auto_margins(int parent_width)							LITEHTML_EMPTY_FUNC
const litehtml::background* litehtml::element::get_background(bool own_only)		LITEHTML_RETURN_FUNC(0)
litehtml::element::ptr litehtml::element::get_element_by_point(int x, int y, int client_x, int client_y)	LITEHTML_RETURN_FUNC(0)
litehtml::element::ptr litehtml::element::get_child_by_point(int x, int y, int client_x, int client_y, draw_flag flag, int zindex) LITEHTML_RETURN_FUNC(0)
void litehtml::element::get_line_left_right( int y, int def_right, int& ln_left, int& ln_right ) LITEHTML_EMPTY_FUNC
void litehtml::element::add_style( const litehtml::style& st, const litehtml::selector_specificity& spec )						LITEHTML_EMPTY_FUNC
void litehtml::element::select_all(const css_selector& selector, litehtml::elements_vector& res)	LITEHTML_EMPTY_FUNC
litehtml::elements_vector litehtml::element::select_all(const litehtml::css_selector& selector)	 LITEHTML_RETURN_FUNC(litehtml::elements_vector())
litehtml::elements_vector litehtml::element::select_all(const litehtml::tstring& selector)			 LITEHTML_RETURN_FUNC(litehtml::elements_vector())
litehtml::element::ptr litehtml::element::select_one( const css_selector& selector ) LITEHTML_RETURN_FUNC(0)
litehtml::element::ptr litehtml::element::select_one( const tstring& selector )		LITEHTML_RETURN_FUNC(0)
litehtml::element::ptr litehtml::element::find_adjacent_sibling(const element::ptr& el, const css_selector& selector, bool apply_pseudo /*= true*/, bool* is_pseudo /*= 0*/) LITEHTML_RETURN_FUNC(0)
litehtml::element::ptr litehtml::element::find_sibling(const element::ptr& el, const css_selector& selector, bool apply_pseudo /*= true*/, bool* is_pseudo /*= 0*/) LITEHTML_RETURN_FUNC(0)
bool litehtml::element::is_nth_last_child(const element::ptr& el, int num, int off, bool of_type) const		LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_nth_child(const element::ptr&, int num, int off, bool of_type) const		LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_only_child(const element::ptr& el, bool of_type)	 const	LITEHTML_RETURN_FUNC(false)
litehtml::overflow litehtml::element::get_overflow() const							LITEHTML_RETURN_FUNC(overflow_visible)
void litehtml::element::draw_children( uint_ptr hdc, int x, int y, const position* clip, draw_flag flag, int zindex ) LITEHTML_EMPTY_FUNC
void litehtml::element::draw_stacking_context( uint_ptr hdc, int x, int y, const position* clip, bool with_positioned ) LITEHTML_EMPTY_FUNC
void litehtml::element::render_positioned(render_type rt)							LITEHTML_EMPTY_FUNC
int litehtml::element::get_zindex() const											LITEHTML_RETURN_FUNC(0)
bool litehtml::element::fetch_positioned()											LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_stacking_participant() const								LITEHTML_RETURN_FUNC(is_positioned())
bool litehtml::element::is_stacking_context() const									LITEHTML_RETURN_FUNC(false)
litehtml::visibility litehtml::element::get_visibility() const						LITEHTML_RETURN_FUNC(visibility_visible)
float litehtml::element::get_opacity_cum() const									LITEHTML_RETURN_FUNC(1.0f)
void litehtml::element::apply_vertical_align()										LITEHTML_EMPTY_FUNC
void litehtml::element::set_css_width( css_length& w )								LITEHTML_EMPTY_FUNC
litehtml::element::ptr litehtml::element::get_child( int idx ) const				LITEHTML_RETURN_FUNC(0)
size_t litehtml::element::get_children_count() const								LITEHTML_RETURN_FUNC(0)
void litehtml::element::calc_outlines( int parent_width )							LITEHTML_EMPTY_FUNC
litehtml::css_length litehtml::element::get_css_width() const						LITEHTML_RETURN_FUNC(css_length())
litehtml::css_length litehtml::element::get_css_height() const						LITEHTML_RETURN_FUNC(css_length())
litehtml::element_clear litehtml::element::get_clear() const						LITEHTML_RETURN_FUNC(clear_none)
litehtml::css_length litehtml::element::get_css_left() const						LITEHTML_RETURN_FUNC(css_length())
litehtml::css_length litehtml::element::get_css_right() const						LITEHTML_RETURN_FUNC(css_length())
litehtml::css_length litehtml::element::get_css_top() const							LITEHTML_RETURN_FUNC(css_length())
litehtml::css_length litehtml::element::get_css_bottom() const						LITEHTML_RETURN_FUNC(css_length())
litehtml::css_offsets litehtml::element::get_css_offsets() const					LITEHTML_RETURN_FUNC(css_offsets())
litehtml::vertical_align litehtml::element::get_vertical_align() const				LITEHTML_RETURN_FUNC(va_baseline)
int litehtml::element::place_element(const ptr &el, int max_width)					LITEHTML_RETURN_FUNC(0)
int litehtml::element::render_inline(const ptr &container, int max_width)			LITEHTML_RETURN_FUNC(0)
void litehtml::element::add_positioned(const ptr &el)							LITEHTML_EMPTY_FUNC
int litehtml::element::find_next_line_top( int top, int width, int def_right )		LITEHTML_RETURN_FUNC(0)
litehtml::element_float litehtml::element::get_float() const						LITEHTML_RETURN_FUNC(float_none)
void litehtml::element::add_float(const ptr &el, int x, int y)					LITEHTML_EMPTY_FUNC
void litehtml::element::update_floats(int dy, const ptr &parent)					LITEHTML_EMPTY_FUNC
int litehtml::element::get_line_left( int y )										LITEHTML_RETURN_FUNC(0)
int litehtml::element::get_line_right( int y, int def_right )						LITEHTML_RETURN_FUNC(def_right)
int litehtml::element::get_left_floats_height() const								LITEHTML_RETURN_FUNC(0)
int litehtml::element::get_right_floats_height() const								LITEHTML_RETURN_FUNC(0)
int litehtml::element::get_floats_height(element_float el_float) const				LITEHTML_RETURN_FUNC(0)
bool litehtml::element::is_floats_holder() const									LITEHTML_RETURN_FUNC(false)
void litehtml::element::get_content_size( size& sz, int max_width )					LITEHTML_EMPTY_FUNC
void litehtml::element::init()														LITEHTML_EMPTY_FUNC
int litehtml::element::render( int x, int y, int max_width, bool second_pass )		LITEHTML_RETURN_FUNC(0)
bool litehtml::element::appendChild(const ptr &el)						LITEHTML_RETURN_FUNC(false)
bool litehtml::element::removeChild(const ptr &el)						LITEHTML_RETURN_FUNC(false)
bool litehtml::element::insertBefore(const ptr &el, const ptr &ref)	LITEHTML_RETURN_FUNC(false)
void litehtml::element::clearRecursive()											LITEHTML_EMPTY_FUNC
void litehtml::element::reset_generated()									LITEHTML_EMPTY_FUNC
const litehtml::tchar_t* litehtml::element::get_tagName() const						LITEHTML_RETURN_FUNC(_t(""))
bool litehtml::element::is_html_tag() const
{
	return false;
}
bool litehtml::element::is_comment() const
{
	return false;
}
void litehtml::element::set_tagName( const tchar_t* tag )							LITEHTML_EMPTY_FUNC
void litehtml::element::set_data( const tchar_t* data )								LITEHTML_EMPTY_FUNC
void litehtml::element::set_data_replace( const tchar_t* data )						LITEHTML_EMPTY_FUNC
void litehtml::element::set_attr( const tchar_t* name, const tchar_t* val )			LITEHTML_EMPTY_FUNC
void litehtml::element::remove_attr( const tchar_t* name )					LITEHTML_EMPTY_FUNC
void litehtml::element::apply_stylesheet( const litehtml::css& stylesheet )
{
	/* Non-html_tag nodes (el_text, el_comment) carry no selector-matchable
	 * state, but they must still be marked styled so a later
	 * style_detached_subtree() walk does not revisit them. */
	(void)stylesheet;
	m_sheets_applied = true;
}
void litehtml::element::refresh_styles()											LITEHTML_EMPTY_FUNC
void litehtml::element::on_click()													LITEHTML_EMPTY_FUNC
void litehtml::element::init_font()													LITEHTML_EMPTY_FUNC
void litehtml::element::get_inline_boxes( position::vector& boxes )					LITEHTML_EMPTY_FUNC
void litehtml::element::parse_styles( bool is_reparse /*= false*/ )					LITEHTML_EMPTY_FUNC
const litehtml::tchar_t* litehtml::element::get_attr( const tchar_t* name, const tchar_t* def /*= 0*/ )	LITEHTML_RETURN_FUNC(def)
bool litehtml::element::is_white_space() const										LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_body() const												LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_break() const											LITEHTML_RETURN_FUNC(false)
int litehtml::element::get_base_line()												LITEHTML_RETURN_FUNC(0)
bool litehtml::element::on_mouse_over()												LITEHTML_RETURN_FUNC(false)
bool litehtml::element::on_mouse_leave()											LITEHTML_RETURN_FUNC(false)
bool litehtml::element::on_lbutton_down()											LITEHTML_RETURN_FUNC(false)
bool litehtml::element::on_lbutton_up()												LITEHTML_RETURN_FUNC(false)
bool litehtml::element::find_styles_changes( position::vector& redraw_boxes, int x, int y )	LITEHTML_RETURN_FUNC(false)
const litehtml::tchar_t* litehtml::element::get_cursor()							LITEHTML_RETURN_FUNC(0)
litehtml::white_space litehtml::element::get_white_space() const					LITEHTML_RETURN_FUNC(white_space_normal)
litehtml::style_display litehtml::element::get_display() const						LITEHTML_RETURN_FUNC(display_none)
litehtml::element::ptr litehtml::element::clone_node(bool deep)						LITEHTML_RETURN_FUNC(0)
bool litehtml::element::set_pseudo_class( const tchar_t* pclass, bool add )			LITEHTML_RETURN_FUNC(false)
bool litehtml::element::set_class( const tchar_t* pclass, bool add )				LITEHTML_RETURN_FUNC(false)
litehtml::element_position litehtml::element::get_element_position(css_offsets* offsets) const			LITEHTML_RETURN_FUNC(element_position_static)
bool litehtml::element::is_replaced() const											LITEHTML_RETURN_FUNC(false)
int litehtml::element::line_height() const											LITEHTML_RETURN_FUNC(0)
bool litehtml::element::is_line_height_normal() const							LITEHTML_RETURN_FUNC(false)
float litehtml::element::line_height_factor() const								LITEHTML_RETURN_FUNC(0.0f)
int litehtml::element::letter_spacing() const									LITEHTML_RETURN_FUNC(0)
litehtml::text_align litehtml::element::get_text_align() const						LITEHTML_RETURN_FUNC(text_align_left)
litehtml::text_transform litehtml::element::get_text_transform() const				LITEHTML_RETURN_FUNC(text_transform_none)
void litehtml::element::draw( uint_ptr hdc, int x, int y, const position* clip )	LITEHTML_EMPTY_FUNC
void litehtml::element::draw_background( uint_ptr hdc, int x, int y, const position* clip )	LITEHTML_EMPTY_FUNC
const litehtml::tchar_t* litehtml::element::get_style_property_own( const tchar_t* name ) const	LITEHTML_RETURN_FUNC(0)
const litehtml::tchar_t* litehtml::element::get_style_property( const tchar_t* name, bool inherited, const tchar_t* def /*= 0*/ )	LITEHTML_RETURN_FUNC(0)
litehtml::uint_ptr litehtml::element::get_font( font_metrics* fm /*= 0*/ )			LITEHTML_RETURN_FUNC(0)
int litehtml::element::get_font_size()	const										LITEHTML_RETURN_FUNC(0)
void litehtml::element::get_text( tstring& text )									LITEHTML_EMPTY_FUNC
void litehtml::element::parse_attributes()											LITEHTML_EMPTY_FUNC
int litehtml::element::select( const css_selector& selector, bool apply_pseudo)		LITEHTML_RETURN_FUNC(select_no_match)
int litehtml::element::select( const css_element_selector& selector, bool apply_pseudo /*= true*/ )	LITEHTML_RETURN_FUNC(select_no_match)
void litehtml::element::add_widget_part_style( const tstring& part, const litehtml::style& st )
{
	(void) part;
	(void) st;
}
litehtml::element::ptr litehtml::element::find_ancestor(const css_selector& selector, bool apply_pseudo, bool* is_pseudo)	LITEHTML_RETURN_FUNC(0)
bool litehtml::element::is_first_child_inline(const element::ptr& el) const			LITEHTML_RETURN_FUNC(false)
bool litehtml::element::is_last_child_inline(const element::ptr& el)				LITEHTML_RETURN_FUNC(false)
bool litehtml::element::have_inline_child() const									LITEHTML_RETURN_FUNC(false)
