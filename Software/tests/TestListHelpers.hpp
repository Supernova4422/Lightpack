/*
 * TestListHelpers.hpp
 *
 * Qt 5 / Qt 6 portable helpers for building pre-sized QLists in tests.
 * Qt 6's QList is QVector and has QList(qsizetype size[, const T &value]),
 * but Qt 5's QList does not provide those constructors.
 */

#pragma once

#include <QList>

template <typename T>
inline QList<T> makeFilledList(int count, const T &value = T())
{
	QList<T> list;
	list.reserve(count);
	for (int i = 0; i < count; ++i)
		list.append(value);
	return list;
}
