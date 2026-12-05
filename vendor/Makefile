.PHONY: update

update:
	git submodule update --init --remote --checkout -- vendor-package-manager
	node vendor-package-manager/src/cli.ts vendor
	# Only keep the test dependency's public header.
	rm -f vendor/include/boost/ut.cppm
