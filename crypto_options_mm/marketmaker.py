"""Two-sided option quoting with inventory skew and Greeks risk loading.

The quote engine prices with Black-76, then shifts the mid by an inventory
skew and widens the spread by a risk loading proportional to the book's
shadow-gamma and vega/vomma exposure.  A separate futures hedge plan (see
``hedge.py``) keeps the directional book within the target band.

This is deliberately simple: it is a research harness for testing hedging
ideas, not a production quoting engine with adverse-selection/queue models.
"""

from __future__ import annotations

from dataclasses import dataclass
from math import sqrt

from .pricing import Greeks
from .shadow import SpotVolModel, shadow_gamma


@dataclass(frozen=True)
class Quote:
    bid: float
    ask: float
    mid: float
    bid_size: float
    ask_size: float
    skew: float
    half_spread: float


@dataclass(frozen=True)
class QuoteEngine:
    """Configuration for inventory-aware quoting.

    base_half_spread  minimum half-spread in price units
    gamma_risk        spread loading per unit of shadow gamma (USD price units)
    vega_risk         spread loading per unit of vega
    inventory_skew    mid shift per unit of inventory (price per contract)
    max_inventory     absolute inventory cap before quoting one-sided
    max_size          maximum size per side
    """

    base_half_spread: float = 1.0
    gamma_risk: float = 0.0
    vega_risk: float = 0.0
    inventory_skew: float = 0.0
    max_inventory: float = 100.0
    max_size: float = 10.0

    def quote(
        self,
        greeks: Greeks,
        inventory: float,
        model: SpotVolModel,
    ) -> Quote:
        fair = greeks.price
        g_eff = shadow_gamma(greeks, model)
        half = (
            self.base_half_spread
            + self.gamma_risk * abs(g_eff)
            + self.vega_risk * abs(greeks.vega)
        )
        if half <= 0:
            raise ValueError("half-spread must be positive")

        skew = -self.inventory_skew * inventory
        mid = fair + skew
        bid = mid - half
        ask = mid + half

        # Cap at max_inventory: beyond the cap only quote the reducing side.
        bid_size = self.max_size
        ask_size = self.max_size
        if inventory >= self.max_inventory:
            ask_size = 0.0
        elif inventory <= -self.max_inventory:
            bid_size = 0.0

        return Quote(bid, ask, mid, bid_size, ask_size, skew, half)

    def quote_from_size(
        self,
        bid: float,
        ask: float,
        mid: float,
        bid_size: float,
        ask_size: float,
        skew: float,
        half_spread: float,
    ) -> Quote:
        """Convenience constructor for externally computed quotes."""
        return Quote(bid, ask, mid, bid_size, ask_size, skew, half_spread)
