import Foundation

/// Sunrise and sunset for one day and place, as local minutes of the day (NOAA's approximation, within a minute or two).
struct SunTimes: Equatable {
    var sunriseMinute: Int
    var sunsetMinute: Int

    /// Nil on days the sun does not rise or does not set (polar day or night).
    static func calculateSunTimes(on date: Date, latitude: Double, longitude: Double, timeZone: TimeZone = .current) -> SunTimes? {
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = timeZone
        guard let dayOfYear = calendar.ordinality(of: .day, in: .year, for: date) else { return nil }
        let yearAngle = 2 * Double.pi / 365 * Double(dayOfYear - 1)
        let equationOfTimeMinutes = 229.18 * (0.000075 + 0.001868 * cos(yearAngle) - 0.032077 * sin(yearAngle)
            - 0.014615 * cos(2 * yearAngle) - 0.040849 * sin(2 * yearAngle))
        let declination = 0.006918 - 0.399912 * cos(yearAngle) + 0.070257 * sin(yearAngle) - 0.006758 * cos(2 * yearAngle)
            + 0.000907 * sin(2 * yearAngle) - 0.002697 * cos(3 * yearAngle) + 0.00148 * sin(3 * yearAngle)
        let latitudeRadians = latitude * .pi / 180
        // 90.833°: the sun's centre below the horizon when its upper edge appears, refraction included.
        let hourAngleCosine = cos(90.833 * .pi / 180) / (cos(latitudeRadians) * cos(declination))
            - tan(latitudeRadians) * tan(declination)
        guard abs(hourAngleCosine) <= 1 else { return nil }
        let hourAngleDegrees = acos(hourAngleCosine) * 180 / .pi
        let utcOffsetMinutes = Double(timeZone.secondsFromGMT(for: date)) / 60
        func convertToLocalMinute(_ utcMinute: Double) -> Int {
            ((Int((utcMinute + utcOffsetMinutes).rounded()) % 1440) + 1440) % 1440
        }
        return SunTimes(
            sunriseMinute: convertToLocalMinute(720 - 4 * (longitude + hourAngleDegrees) - equationOfTimeMinutes),
            sunsetMinute: convertToLocalMinute(720 - 4 * (longitude - hourAngleDegrees) - equationOfTimeMinutes)
        )
    }

    /// "06:32" style.
    static func formatMinute(_ minuteOfDay: Int) -> String {
        String(format: "%02d:%02d", minuteOfDay / 60, minuteOfDay % 60)
    }
}
