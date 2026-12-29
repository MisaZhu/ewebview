#include "html.h"
#include "context.h"
#include "stylesheet.h"


void litehtml::context::load_master_stylesheet( const tchar_t* str )
{
	m_master_css.parse_stylesheet(str, 0, nullptr, nullptr);
	// The master sheet is the UA origin. Keep its internal specificity
	// ordering, but let even a universal author rule override UA defaults
	// (e.g. nested-list markers and default block margins).
	for(auto* selector : m_master_css.selectors())
		selector->m_specificity.a = -1;
	m_master_css.sort_selectors();
}
