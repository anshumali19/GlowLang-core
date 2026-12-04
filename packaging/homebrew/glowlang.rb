# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.15.0"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.15.0/glowlang-macos-arm64.tar.gz"
      sha256 "056ba228e0da08073a0478f6725cd5e7d159d5168bb1b7722873ccd1b2663e33"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.15.0/glowlang-macos-x64.tar.gz"
      sha256 "5a044f2666f7456b86440aee30b793beaaa2204c51a201bf795f1ab620d6004a"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.15.0/glowlang-linux-x64.tar.gz"
    sha256 "e5808b41c2c4d2e6916042c667d848336861650d192494c628ab4c07fdafd53e"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
