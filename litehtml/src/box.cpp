#include "html.h"
#include "box.h"
#include "document.h"
#include "html_tag.h"


litehtml::box_type litehtml::block_box::get_type()
{
	return box_block;
}

int litehtml::block_box::height()
{
	return m_element->height();
}

int litehtml::block_box::width()
{
	return m_element->width();
}

void litehtml::block_box::add_element(const element::ptr &el)
{
	m_element = el;
	el->m_box = this;
}

void litehtml::block_box::finish(bool last_box)
{
	if(!m_element) return;
	m_element->apply_relative_shift(m_box_right - m_box_left);
}

bool litehtml::block_box::can_hold(const element::ptr &el, white_space ws)
{
	if(m_element || el->is_inline_box())
	{
		return false;
	}
	return true;
}

bool litehtml::block_box::is_empty()
{
	if(m_element)
	{
		return false;
	}
	return true;
}

int litehtml::block_box::baseline()
{
	if(m_element)
	{
		return m_element->get_base_line();
	}
	return 0;
}

void litehtml::block_box::get_elements( elements_vector& els )
{
	els.push_back(m_element);
}

int litehtml::block_box::top_margin()
{
	if(m_element && m_element->collapse_top_margin())
	{
		return m_element->m_margins.top;
	}
	return 0;
}

int litehtml::block_box::bottom_margin()
{
	if(m_element && m_element->collapse_bottom_margin())
	{
		return m_element->m_margins.bottom;
	}
	return 0;
}

void litehtml::block_box::y_shift( int shift )
{
	m_box_top += shift;
	if(m_element)
	{
		m_element->m_pos.y += shift;
	}
}

void litehtml::block_box::new_width( int left, int right, elements_vector& els )
{

}

//////////////////////////////////////////////////////////////////////////

litehtml::box_type litehtml::line_box::get_type()
{
	return box_line;
}

int litehtml::line_box::height()
{
	return m_height;
}

int litehtml::line_box::width()
{
	return m_width;
}

void litehtml::line_box::add_element(const element::ptr &el)
{
	el->m_skip	= false;
	el->m_box	= 0;
	bool add	= true;
	if( (m_items.empty() && el->is_white_space()) || el->is_break() )
	{
		el->m_skip = true;
	} else if(el->is_white_space())
	{
		if (have_last_space())
		{
			add = false;
			el->m_skip = true;
		}
	}

	if(add)
	{
		el->m_box = this;
		m_items.push_back(el);

		if(!el->m_skip)
		{
			int el_shift_left	= el->get_inline_shift_left();
			int el_shift_right	= el->get_inline_shift_right();

			el->m_pos.x	= m_box_left + m_width + el_shift_left + el->content_margins_left();
			el->m_pos.y	= m_box_top + el->content_margins_top();
			m_width		+= el->width() + el_shift_left + el_shift_right;
		}
	}
}

void litehtml::line_box::finish(bool last_box)
{
	if(is_empty())
	{
		for(const auto& el : m_items)
		{
			el->m_skip = true;
			el->m_box = nullptr;
		}
		m_height = 0;
		return;
	}

	for(auto i = m_items.rbegin(); i != m_items.rend(); i++)
	{
		if((*i)->is_white_space() || (*i)->is_break())
		{
			if(!(*i)->m_skip)
			{
				(*i)->m_skip = true;
				m_width -= (*i)->width();
			}
		} else
		{
			break;
		}
	}

	int add_x = 0;
	switch(m_text_align)
	{
	case text_align_right:
		if(m_width < (m_box_right - m_box_left))
		{
			add_x = (m_box_right - m_box_left) - m_width;
		}
		break;
	case text_align_center:
		if(m_width < (m_box_right - m_box_left))
		{
			add_x = ((m_box_right - m_box_left) - m_width) / 2;
		}
		break;
	default:
		add_x = 0;
	}

	// Coordinates here are relative to the common baseline. Each run has
	// its own half-leading, which may be negative. Combining the tallest
	// font with the largest line-height loses mixed-font ascents/descents.
	auto ascent = [](const font_metrics& fm, int height) {
		int leading = height - fm.height;
		return fm.ascent + (leading - (leading < 0 ? 1 : 0)) / 2;
	};
	int above = ascent(m_font_metrics, m_line_height);
	int below = m_line_height - above;
	const bool quirks = m_items.front()->get_document()->quirks_mode();
	bool has_baseline = !quirks;
	int top_height = 0, bottom_height = 0, center_height = 0;

	// Top/bottom and baseline-shift:center align to the final line box,
	// not the partially constructed line at their source-order position.
	struct aligned_item {
		element::ptr el;
		int height, inset;
		vertical_align align;
		bool center;
	};
	std::vector<aligned_item> deferred;
	for(const auto& el : m_items)
	{
		if(el->m_skip && !el->is_break()) continue;
		if(quirks && el->is_break() && !is_break_only()) continue;
		el->m_pos.x += add_x;

		bool text = el->get_display() == display_inline_text;
		auto owner = text ? el->parent() : el;
		if(text && owner && owner->get_display() != display_inline) owner = nullptr;
		auto align = owner ? owner->get_vertical_align() : va_baseline;
		const auto* shift = owner ? owner->get_style_property_own(_t("baseline-shift")) : nullptr;
		bool center = shift && !t_strcasecmp(shift, _t("center"));
		int height, inset, baseline;
		if(text || el->is_break() || (el->get_display() == display_inline && !el->is_replaced()))
		{
			font_metrics fm;
			el->get_font(&fm);
			height = el->line_height();
			baseline = ascent(fm, height);
			inset = baseline - fm.ascent;
		}
		else
		{
			height = el->height();
			inset = el->content_margins_top();
			baseline = height - el->get_base_line();
		}
		if(center || align == va_top || align == va_bottom)
		{
			int& limit = center ? center_height : align == va_top ? top_height : bottom_height;
			limit = std::max(limit, height);
			deferred.push_back({el, height, inset, align, center});
			continue;
		}
		int top = -baseline;
		switch(align)
		{
		case va_text_top: top = -m_font_metrics.ascent; break;
		case va_text_bottom: top = m_font_metrics.height - m_font_metrics.ascent - height; break;
		case va_middle: top = -(m_font_metrics.x_height + height) / 2; break;
		case va_super: top -= m_font_metrics.x_height; break;
		case va_sub: top += m_font_metrics.x_height / 2; break;
		default: break;
		}
		el->m_pos.y = top + inset;
		above = has_baseline ? std::max(above, -top) : -top;
		below = has_baseline ? std::max(below, top + height) : top + height;
		has_baseline = true;
	}
	if(!has_baseline) above = below = 0;
	below = std::max(below, top_height - above);
	above = std::max(above, bottom_height - below);
	int extra = std::max(0, center_height - above - below);
	above += extra / 2;
	below += extra - extra / 2;
	m_height = above + below;
	m_baseline = below; // distance from the bottom, as used by inline-block
	for(const auto& item : deferred)
	{
		int offset = item.center ? (m_height - item.height) / 2 :
			item.align == va_top ? 0 : m_height - item.height;
		item.el->m_pos.y = offset + item.inset - above;
	}
	for(const auto& el : m_items)
	{
		if(el->m_skip) continue;
		el->m_pos.y += m_box_top + above;
		el->apply_relative_shift(m_box_right - m_box_left);
	}
}

int litehtml::line_box::trim_text(bool start, bool end)
{
	// Trim to the root inline's text edges, preserving ink overflow and
	// the relative placement of all baseline- and edge-aligned boxes.
	const int before = start ? m_height - m_baseline - m_font_metrics.ascent : 0;
	const int after = end ? m_baseline - (m_font_metrics.height - m_font_metrics.ascent) : 0;
	if(before)
		for(const auto& el : m_items) el->m_pos.y -= before;
	m_height -= before + after;
	m_baseline -= after;
	return before + after;
}

bool litehtml::line_box::can_hold(const element::ptr &el, white_space ws)
{
	if(!el->is_inline_box()) return false;

	// A forced break terminates its own line, including a leading or
	// consecutive break. The next run starts a fresh line.
	if(!m_items.empty() && m_items.back()->is_break()) return false;
	if(el->is_break()) return true;

	if(ws == white_space_nowrap || ws == white_space_pre)
	{
		return true;
	}

	// A negative end margin moves the next cursor, but does not make
	// room for the preceding glyphs when choosing a soft wrap.
	if(m_box_left + m_width + el->width() + el->get_inline_shift_left() +
		std::max(0, el->get_inline_shift_right()) > m_wrap_right)
	{
		return false;
	}

	return true;
}

bool litehtml::line_box::have_last_space()
{
	bool ret = false;
	for (auto i = m_items.rbegin(); i != m_items.rend() && !ret; i++)
	{
		if((*i)->is_white_space() || (*i)->is_break())
		{
			ret = true;
		} else
		{
			break;
		}
	}
	return ret;
}

bool litehtml::line_box::is_empty()
{
	if(m_items.empty()) return true;
	for (auto i = m_items.rbegin(); i != m_items.rend(); i++)
	{
		auto el = *i;
		if(el->get_display() == display_inline && !el->is_replaced() &&
			!el->margin_left() && !el->margin_right() && !el->m_padding.width() &&
			!el->m_borders.width() && !el->get_inline_shift_left() && !el->get_inline_shift_right())
			continue;
		if(!el->m_skip || el->is_break())
		{
			return false;
		}
	}
	return true;
}

int litehtml::line_box::baseline()
{
	return m_baseline;
}

void litehtml::line_box::get_elements( elements_vector& els )
{
	els.insert(els.begin(), m_items.begin(), m_items.end());
}

int litehtml::line_box::top_margin()
{
	return 0;
}

int litehtml::line_box::bottom_margin()
{
	return 0;
}

void litehtml::line_box::y_shift( int shift )
{
	m_box_top += shift;
	for (auto& el : m_items)
	{
		el->m_pos.y += shift;
	}
}

bool litehtml::line_box::is_break_only()
{
	for(const auto& el : m_items)
		if(!el->m_skip) return false;
	return true;
}

void litehtml::line_box::new_width( int left, int right, elements_vector& els )
{
	int add = left - m_box_left;
	if(add)
	{
		int wrap_width = m_wrap_right - m_box_left;
		m_box_left	= left;
		m_box_right	= right;
		m_wrap_right = std::min(right, left + wrap_width);
		m_width = 0;
		auto remove_begin = m_items.end();
		for (auto i = m_items.begin() + 1; i != m_items.end(); i++)
		{
			element::ptr el = (*i);

			if(!el->m_skip)
			{
				if(m_box_left + m_width + el->width() + std::max(0, el->get_inline_shift_right()) + el->get_inline_shift_left() > m_wrap_right)
				{
					remove_begin = i;
					break;
				} else
				{
					el->m_pos.x += add;
					m_width += el->width() + el->get_inline_shift_right() + el->get_inline_shift_left();
				}
			}
		}
		if(remove_begin != m_items.end())
		{
			els.insert(els.begin(), remove_begin, m_items.end());
			m_items.erase(remove_begin, m_items.end());

			for(const auto& el : els)
			{
				el->m_box = 0;
			}
		}
	}
}

